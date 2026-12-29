#include "render_metrics.hpp"
// ==========================================================================
// TilePool — Tile grid, worker pool, and tile-aware display list replay.
//
// Phase 2 of the multi-threaded rendering proposal.
// ==========================================================================

#include "render.hpp"
#include "lib/log.h"
#include "lib/mem_factory.h"
#include "lib/mem.h"
#include "lib/memtrack.h"
#include "lib/math_checked.hpp"
#include <string.h>
#include <math.h>
#ifdef _WIN32
#include <windows.h>
static inline int get_cpu_count() {
    SYSTEM_INFO si; GetSystemInfo(&si); return (int)si.dwNumberOfProcessors;
}
#else
#include <unistd.h>
static inline int get_cpu_count() { return (int)sysconf(_SC_NPROCESSORS_ONLN); }
#endif

// ThorVG's shared raster state can be touched by distinct tile canvases, so a
// worker must keep canvas setup and replay in one serialized operation.
static pthread_mutex_t s_thorvg_tile_mutex = PTHREAD_MUTEX_INITIALIZER;

// Each worker retains its own ThorVG canvas and scratch arena between jobs.

// ============================================================================
// TileGrid
// ============================================================================

void TileGrid::init(int surface_w, int surface_h, float raster_scale) {
    memset(this, 0, sizeof(TileGrid));
    this->raster_scale = raster_scale;
    this->surface_w = surface_w;
    this->surface_h = surface_h;

    int tile_px = (int)(TILE_SIZE_CSS * raster_scale); // INT_CAST_OK: physical tile dimension
    if (tile_px <= 0) tile_px = TILE_SIZE_CSS;

    if (surface_w <= 0 || surface_h <= 0) return;
    cols = 1 + (surface_w - 1) / tile_px;
    rows = 1 + (surface_h - 1) / tile_px;
    if (rows > INT_MAX / cols) return;
    total = cols * rows;

    size_t pixel_count = 0;
    if (!lam::checked_mul((size_t)surface_w, (size_t)surface_h, &pixel_count) ||
        pixel_count > SIZE_MAX / sizeof(uint32_t) || (size_t)total > SIZE_MAX / sizeof(Tile)) {
        log_error("[TILE_GRID] pixel slab size overflow for surface=%dx%d", surface_w, surface_h);
        memset(this, 0, sizeof(TileGrid));
        return;
    }

    tiles = lam::own_arr((Tile*)mem_calloc(total, sizeof(Tile), MEM_CAT_RENDER));
    // Tile buffers are slices of one slab so grid teardown cannot miss per-tile allocations.
    pixel_slab = lam::own_arr((uint32_t*)mem_calloc(pixel_count, sizeof(uint32_t), MEM_CAT_RENDER));
    pixel_slab_count = pixel_count;
    if (!tiles || !pixel_slab) {
        log_error("[TILE_GRID] failed to allocate %d tiles and %zu pixels", total, pixel_count);
        destroy();
        return;
    }

    uint32_t* next_pixels = pixel_slab;
    for (int r = 0; r < rows; r++) {
        for (int c = 0; c < cols; c++) {
            int idx = r * cols + c;
            Tile* tile = &tiles[idx];
            tile->col = c;
            tile->row = r;
            tile->x = (float)(c * tile_px);
            tile->y = (float)(r * tile_px);
            int remaining_w = surface_w - c * tile_px;
            int remaining_h = surface_h - r * tile_px;
            tile->pixel_w = remaining_w < tile_px ? remaining_w : tile_px;
            tile->pixel_h = remaining_h < tile_px ? remaining_h : tile_px;
            tile->w = (float)tile->pixel_w;
            tile->h = (float)tile->pixel_h;
            tile->stride = tile->pixel_w;
            tile->pixels = lam::up(next_pixels);
            next_pixels += (size_t)tile->pixel_w * (size_t)tile->pixel_h;
        }
    }

    log_debug("[TILE_GRID] %dx%d tiles (%d total), tile_px=%d, surface=%dx%d scale=%.1f",
              cols, rows, total, tile_px, surface_w, surface_h, raster_scale);
}

void TileGrid::destroy() {
    lam::free_owned(tiles);
    lam::free_owned(pixel_slab);
    pixel_slab_count = 0;
    total = 0;
}

void TileGrid::clear(uint32_t color) {
    for (int i = 0; i < total; i++) {
        Tile* tile = &tiles[i];
        uint32_t* px = tile->pixels;
        size_t count = (size_t)tile->pixel_w * tile->pixel_h;
        if (color == 0) {
            memset(px, 0, count * sizeof(uint32_t));
        } else {
            for (size_t j = 0; j < count; j++) {
                px[j] = color;
            }
        }
    }
}

void TileGrid::composite(ImageSurface* surface) {
    if (!surface || !surface->pixels) return;
    uint32_t* dst = (uint32_t*)surface->pixels;
    int dst_stride = surface->pitch / 4;  // pitch is in bytes, stride in pixels

    for (int i = 0; i < total; i++) {
        Tile* tile = &tiles[i];
        int tx = (int)tile->x;
        int ty = (int)tile->y;

        for (int row = 0; row < tile->pixel_h; row++) {
            int dst_y = ty + row;
            if (dst_y >= surface->height) break;
            memcpy(dst + dst_y * dst_stride + tx,
                   tile->pixels + row * tile->stride,
                   tile->pixel_w * sizeof(uint32_t));
        }
    }
}

void tile_grid_init(TileGrid* grid, int surface_w, int surface_h, float raster_scale) {
    if (grid) grid->init(surface_w, surface_h, raster_scale);
}

void tile_grid_destroy(TileGrid* grid) {
    if (grid) grid->destroy();
}

void tile_grid_clear(TileGrid* grid, uint32_t color) {
    if (grid) grid->clear(color);
}

void tile_grid_composite(TileGrid* grid, ImageSurface* surface) {
    if (grid) grid->composite(surface);
}

// ============================================================================
// RenderPool — worker pool
// ============================================================================

// Thread-local worker state (one per thread, created on first use)
static thread_local WorkerState tl_worker = {};

void WorkerState::init(Tile* tile) {
    if (initialized) return;
    arena = lam::own(mem_arena_create(mem_context_process(MEM_ROLE_RENDER), MEM_ROLE_RENDER, "tile.arena"));
    if (!arena) return;
    mem_scratch_init(NULL, &scratch, arena, MEM_ROLE_RENDER, "tile.scratch");
    // Now safe to create ThorVG canvas (internally uses malloc/new)
    rdt_vector_init(&vec, tile->pixels, tile->pixel_w, tile->pixel_h, tile->stride);
    initialized = true;
    if (!vec.impl || vec.failed) { destroy(); return; }
    log_debug("[WORKER] thread-local ThorVG canvas + scratch arena initialised");
}

static thread_local bool render_worker_thread = false;

bool render_pool_is_worker_thread() { return render_worker_thread; }

static bool replay_worker_tile(TileJob* job) {
    Tile* tile = job->tile;
    if (!tile || !tile->pixels || !job->display_list) return false;
    if (!tl_worker.initialized) tl_worker.init(tile);
    return tl_worker.initialized && render_replay_tile_job(job, &tl_worker.vec, &tl_worker.scratch);
}

// the worker lock or the single strip encoder owns one expanded buffer at a time.
bool render_replay_tile_job(TileJob* job, RdtVector* vec, ScratchArena* scratch) {
    Tile* tile = job->tile;
    bool expanded = job->sample.w > 0;
    IRect area = expanded ? job->sample : IRect{(int)tile->x, (int)tile->y, tile->pixel_w, tile->pixel_h}; // INT_CAST_OK: physical tile indices
    if (area.w <= 0 || area.h <= 0 || area.w > INT_MAX / 4 ||
        area.x > tile->x || area.y > tile->y ||
        tile->x - area.x > area.w - tile->pixel_w || tile->y - area.y > area.h - tile->pixel_h)
        return false;
    size_t count;
    if (!lam::checked_mul((size_t)area.w, (size_t)area.h, &count) || count > SIZE_MAX / 4) return false;
    ScratchScope scope(scratch);
    uint32_t* pixels = expanded ? scope.array<uint32_t>(count) : tile->pixels.get();
    if (!pixels) return false;
    int stride = expanded ? area.w : tile->stride;
    if (expanded) for (size_t i = 0; i < count; i++) pixels[i] = job->bg_color;
    rdt_vector_set_target(vec, pixels, area.w, area.h, stride);
    if (vec->failed) return false;
    ImageSurface surface = {};
    surface.format = IMAGE_FORMAT_PNG;
    surface.width = area.w;
    surface.height = area.h;
    surface.pitch = stride * 4;
    surface.pixels = pixels;
    surface.alpha_mode = job->alpha_mode;
    dl_replay_tile(job->display_list, vec, &surface, scratch, (float)area.x, (float)area.y,
                   (float)area.w, (float)area.h, job->raster_scale, 0, job->segment.get());
    if (vec->failed) return false;
    if (expanded) {
        size_t offset = (size_t)(tile->y - area.y) * stride + (size_t)(tile->x - area.x);
        for (int row = 0; row < tile->pixel_h; row++)
            memcpy(tile->pixels.get() + (size_t)row * tile->stride,
                   pixels + offset + (size_t)row * stride, (size_t)tile->pixel_w * 4);
    }
    return true;
}

static void* worker_thread_fn(void* arg) {
    RenderPool* pool = (RenderPool*)arg;
    render_worker_thread = true;
    image_surface_mark_render_worker_thread();

    while (true) {
        pthread_mutex_lock(&pool->mutex);

        // wait until there's work available or shutdown
        while (pool->next_job >= pool->job_count && !pool->shutdown) {
            pthread_cond_wait(&pool->work_available, &pool->mutex);
        }
        if (pool->shutdown) {
            pthread_mutex_unlock(&pool->mutex);
            break;
        }

        // grab next job atomically
        int job_idx = pool->next_job++;
        pthread_mutex_unlock(&pool->mutex);

        // double-check in case of spurious wakeup race
        if (job_idx >= pool->job_count) continue;

        RenderPipelineMetricsScope metrics_scope(pool->metrics);
        TileJob* job = &pool->jobs[job_idx];
        bool ok = true;
        if (job->work) {
            // Pure pixel jobs touch disjoint rows and need no ThorVG lock.
            job->work(job->work_context);
        } else {
            {
                RenderMetricTimer timer(&RenderPipelineMetrics::tile_lock_wait_ns);
                pthread_mutex_lock(&s_thorvg_tile_mutex);
            }
            {
                RenderMetricTimer timer(&RenderPipelineMetrics::tile_work_ns);
                ok = replay_worker_tile(job);
            }
            pthread_mutex_unlock(&s_thorvg_tile_mutex);
        }

        // signal completion
        pthread_mutex_lock(&pool->mutex);
        if (!ok) pool->failed = true;
        pool->completed_jobs++;
        if (pool->completed_jobs >= pool->job_count) {
            pthread_cond_signal(&pool->all_done);
        }
        pthread_mutex_unlock(&pool->mutex);
    }

    // cleanup thread-local resources
    pthread_mutex_lock(&s_thorvg_tile_mutex);
    tl_worker.destroy();
    pthread_mutex_unlock(&s_thorvg_tile_mutex);

    return nullptr;
}

void WorkerState::destroy() {
    if (!initialized) return;
    rdt_vector_destroy(&vec);
    scratch_release(&scratch);
    if (arena) {
        mem_arena_destroy(arena);
        arena = nullptr;
    }
    initialized = false;
}

void RenderPool::init(int threads) {
    memset(this, 0, sizeof(RenderPool));

    if (threads <= 0) {
        // auto-detect: hardware concurrency, cap at 8
        threads = get_cpu_count();
        if (threads <= 0) threads = 4;
        if (threads > 8) threads = 8;
    }

    this->threads = lam::own_arr((pthread_t*)mem_calloc(threads, sizeof(pthread_t), MEM_CAT_SYSTEM));
    if (!this->threads) return;
    if (pthread_mutex_init(&mutex, nullptr) == 0) {
        if (pthread_cond_init(&work_available, nullptr) == 0) {
            if (pthread_cond_init(&all_done, nullptr) == 0) {
                // partial startup is usable. Only publish handles that can be joined.
                while (thread_count < threads && !pthread_create(&this->threads[thread_count],
                        nullptr, worker_thread_fn, this)) thread_count++;
                if (thread_count) {
                    log_info("[RENDER_POOL] created %d worker threads", thread_count);
                    return;
                }
                pthread_cond_destroy(&all_done);
            }
            pthread_cond_destroy(&work_available);
        }
        pthread_mutex_destroy(&mutex);
    }
    lam::free_owned(this->threads);
}

void RenderPool::destroy() {
    if (!thread_count) return;
    // signal shutdown
    pthread_mutex_lock(&mutex);
    shutdown = true;
    pthread_cond_broadcast(&work_available);
    pthread_mutex_unlock(&mutex);

    // join all workers
    for (int i = 0; i < thread_count; i++) {
        pthread_join(threads[i], nullptr);
    }

    lam::free_owned(threads);
    pthread_mutex_destroy(&mutex);
    pthread_cond_destroy(&work_available);
    pthread_cond_destroy(&all_done);

    log_info("[RENDER_POOL] destroyed %d worker threads", thread_count);
    memset(this, 0, sizeof(RenderPool));
}

bool RenderPool::dispatch(TileJob* jobs, int count) {
    if (!thread_count || !jobs || count <= 0) return false;
    failed = false;
    pthread_mutex_lock(&mutex);
    metrics = render_pipeline_metrics;
    this->jobs = lam::up(jobs);
    job_count = count;
    next_job = 0;
    completed_jobs = 0;
    pthread_cond_broadcast(&work_available);

    // wait for all jobs to complete
    while (completed_jobs < job_count) {
        pthread_cond_wait(&all_done, &mutex);
    }
    this->jobs = nullptr;
    metrics = nullptr;
    pthread_mutex_unlock(&mutex);
    return !failed;
}

void render_pool_init(RenderPool* pool, int threads) {
    if (pool) pool->init(threads);
}

void render_pool_destroy(RenderPool* pool) {
    if (pool) pool->destroy();
}

bool render_pool_dispatch(RenderPool* pool, TileJob* jobs, int count) {
    // the dispatcher's scope spans its workers, so the queue is released here
    // after they finish rather than on a worker thread
    ImageSurfaceReadScope read_scope;
    return pool && pool->dispatch(jobs, count);
}
