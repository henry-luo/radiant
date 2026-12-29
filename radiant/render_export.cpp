// loading, sizing and retirement belong to the export session, including its host lease.
#include "render.hpp"
#include "scene3d/scene3d.hpp"
#include "export_runtime_host.hpp"
#include "layout.hpp"
#include "layout_paged.hpp"
#include "page_document.hpp"
#include "view_tree_css.hpp"
#include "event.hpp"
#include "network_integration.h"
#include "tagged.hpp"
#include "lambda/input/css/css_engine.hpp"
#include "lib/file.h"
#include "lib/log.h"
#include "lib/mem_factory.h"
#include "lib/str.h"
#include "lib/time_util.h"
#include "lib/uv_loop.h"
#include <pthread.h>
#include <math.h>
#include <float.h>

struct RenderExportRetirement {
    RenderExportSession session;
    RenderExportRetirement* next;
    pthread_t owner_thread;
    bool loop_lease;
    void* borrowed_runtime;
};

// Export evaluators and their deferred owners stay on their original thread.
static thread_local RenderExportRetirement* pending_export_retirements;
static thread_local bool draining_export_retirements;

static void render_paged_origin_error(const PagedLayoutDiagnostic& diagnostic) {
    const RadiantSourceOrigin* origin = diagnostic.origin;
    if (!origin) return;
    fprintf(stderr, "  source <%s>, node %llu", origin->qname, // PRINTF_OK: original source diagnostic.
        (unsigned long long)origin->source.expected_id);
    if (origin->has_range) fprintf(stderr, ", bytes %zu..%zu", origin->start, origin->end); // PRINTF_OK: source range.
    fputc('\n', stderr);
}

static bool render_export_find_page_rule(void* context, const CssRule* rule) {
    if (rule->type == CSS_RULE_PAGE && rule->page) {
        *(bool*)context = true;
        return false;
    }
    return true;
}

static bool render_export_has_page_rule(DomDocument* doc) {
    if (!doc || !doc->services.cached_css_engine) return false;
    CssEngine* engine = (CssEngine*)doc->services.cached_css_engine;
    bool found = false;
    for (int i = 0; i < doc->stylesheet_count && !found; i++) {
        css_stylesheet_visit_active_rules(engine, doc->stylesheets.get()[i],
            render_export_find_page_rule, &found);
    }
    return found;
}

typedef DomDocument* (*RenderExportDocumentLoader)(RenderExportSession* session,
    int layout_width, int layout_height, void* request);

typedef struct RenderExportHtmlRequest {
    const char* html_file;
    InputResourcePolicy resource_policy;
    bool paged;
    const RenderPagedOptions* paged_options;
    bool defer_scripts;
} RenderExportHtmlRequest;

typedef struct RenderExportTransformRequest {
    const char* document_file;
    const LambdaDocumentTransformConfig* transform;
    const LambdaDocumentTransformOption* options;
    int option_count;
    InputResourcePolicy resource_policy;
} RenderExportTransformRequest;

struct RenderExportSourceRequest {
    const char* source;
    const char* base_url;
    bool block_remote_resources;
    bool xhtml;
};
static DocumentJsHostConfig render_export_js_host_config(RenderExportSession* session,
        InputResourcePolicy resource_policy) {
    DocumentJsHostConfig config = {};
    config.ui_context = session->ui_context;
    // one-shot exports settle the selected frame, not recurring page activity (D10.1.7).
    config.auto_close_event_loop = true;
    config.virtual_clock_enabled = true;
    // choose the host's requested frame before loading; export keeps that frame (D10.1.7).
    config.post_load_settle_ms = document_js_host_post_load_settle_ms(0, false);
    config.resource_policy = resource_policy;
    return config;
}

static DomDocument* render_export_load_html_source(RenderExportSession* session,
        int layout_width, int layout_height, void* request) {
    RenderExportSourceRequest* source = (RenderExportSourceRequest*)request;
    DocumentJsHostConfig config = render_export_js_host_config(session,
        source->block_remote_resources ? INPUT_RESOURCE_LOCAL_ONLY : INPUT_RESOURCE_ALLOW_NETWORK);
    if (config.post_load_settle_ms < 0.0) return nullptr;
    Url* base = source->base_url ? url_parse_with_base(source->base_url, session->base_url) : nullptr;
    if (source->base_url && !base) return nullptr;
    DomDocument* doc = load_html_source_doc(source->source, layout_width, layout_height,
        &config, session->print_media, base ? base : session->base_url.get(), source->xhtml);
    if (base) url_destroy(base);
    return doc;
}

static DomDocument* render_export_load_html_document(RenderExportSession* session,
        int layout_width, int layout_height, void* request) {
    RenderExportHtmlRequest* html_request = (RenderExportHtmlRequest*)request;
    DocumentJsHostConfig config = render_export_js_host_config(session,
        html_request ? html_request->resource_policy : INPUT_RESOURCE_ALLOW_NETWORK);
    if (config.post_load_settle_ms < 0.0) return nullptr;
    RenderPagedOptions paged_defaults = render_paged_options_default();
    if (html_request && html_request->paged) config.paged_media = html_request->paged_options ? html_request->paged_options : &paged_defaults;
    return html_request && html_request->html_file
        ? load_html_doc(session->base_url, (char*)html_request->html_file,
            layout_width, layout_height, &config, nullptr, html_request->defer_scripts,
            session->print_media)
        : nullptr;
}

static DomDocument* render_export_load_transform_document(RenderExportSession* session,
        int layout_width, int layout_height, void* request) {
    RenderExportTransformRequest* transform = (RenderExportTransformRequest*)request;
    return transform ? radiant_export_runtime_load_transform(session, layout_width, layout_height,
        transform->document_file, transform->transform, transform->options, transform->option_count,
        transform->resource_policy) : nullptr;
}

struct RenderExportPreviewRequest {
    const char* path;
    const RenderPagedOptions* paged;
};

static DomDocument* render_export_load_preview(RenderExportSession* session,
        int width, int height, void* request) {
    DocumentJsHostConfig config = render_export_js_host_config(session, INPUT_RESOURCE_LOCAL_ONLY);
    auto* preview = (RenderExportPreviewRequest*)request;
    config.paged_media = preview->paged;
    session->ui_context->preview_first_viewport = !preview->paged;
    session->ui_context->preview_still_images = true;
    return load_preview_document(session->base_url, preview->path, width, height, &config, true);
}

static RenderOutputKind render_output_kind_from_file(const char* output_file) {
    if (!output_file) {
        return RENDER_OUTPUT_SCREEN;
    }

    const char* ext = file_path_ext(output_file);
    if (!ext) {
        return RENDER_OUTPUT_PNG;
    }
    if (strcmp(ext, ".jpg") == 0 || strcmp(ext, ".jpeg") == 0) {
        return RENDER_OUTPUT_JPEG;
    }
    if (strcmp(ext, ".pdf") == 0) {
        return RENDER_OUTPUT_PDF;
    }
    if (strcmp(ext, ".svg") == 0) {
        return RENDER_OUTPUT_SVG;
    }
    return RENDER_OUTPUT_PNG;
}

void render_output_target_init(RenderOutputTarget* target, RenderOutputKind kind,
                               const char* output_file) {
    if (!target) {
        return;
    }
    memset(target, 0, sizeof(RenderOutputTarget));
    target->kind = kind;
    target->output_file = lam::up(output_file);
    target->jpeg_quality = 85;
    target->output_scale = 1.0f;
    target->device_scale = 1.0f;
}

void render_output_target_apply_session(RenderOutputTarget* target,
                                        const RenderExportSession* session) {
    if (!target || !session) return;
    target->viewport_width = session->viewport_width;
    target->viewport_height = session->viewport_height;
    target->output_scale = session->output_scale;
    target->device_scale = session->device_scale;
}

enum RenderPagedOptionCode : uint8_t {
    PAGED_OPT_PAGES, PAGED_OPT_EXPORT, PAGED_OPT_THUMBNAIL, PAGED_OPT_GRID, PAGED_OPT_FILL,
    PAGED_OPT_GROUPS, PAGED_OPT_SCALE, PAGED_OPT_PADDING, PAGED_OPT_COLUMN_GAP, PAGED_OPT_ROW_GAP,
    PAGED_OPT_GROUP_GAP, PAGED_OPT_BOOK, PAGED_OPT_BOOK_PAGE, PAGED_OPT_RIGHT_BINDING, PAGED_OPT_LOCAL_RESOURCES,
    PAGED_OPT_IMPORT, PAGED_OPT_IMPORT_LIMIT,
};
struct RenderPagedOptionInfo { const char* name; RenderPagedOptionCode code; bool value; };
static const RenderPagedOptionInfo paged_option_info[] = {
    {"--pages", PAGED_OPT_PAGES, true}, {"--page-range", PAGED_OPT_PAGES, true},
    {"--export-pages", PAGED_OPT_EXPORT, true}, {"--thumbnail-page", PAGED_OPT_THUMBNAIL, true},
    {"--page-grid", PAGED_OPT_GRID, true}, {"--page-fill", PAGED_OPT_FILL, true},
    {"--page-groups", PAGED_OPT_GROUPS, true}, {"--page-scale", PAGED_OPT_SCALE, true},
    {"--page-padding", PAGED_OPT_PADDING, true}, {"--page-column-gap", PAGED_OPT_COLUMN_GAP, true},
    {"--page-row-gap", PAGED_OPT_ROW_GAP, true}, {"--page-group-gap", PAGED_OPT_GROUP_GAP, true},
    {"--book", PAGED_OPT_BOOK, false}, {"--book-page", PAGED_OPT_BOOK_PAGE, true},
    {"--right-binding", PAGED_OPT_RIGHT_BINDING, false},
    {"--block-remote-resources", PAGED_OPT_LOCAL_RESOURCES, false},
    {"--import-pages", PAGED_OPT_IMPORT, true}, {"--import-page-limit", PAGED_OPT_IMPORT_LIMIT, true},
};

static const RenderPagedOptionInfo* paged_option_find(const char* name) {
    if (name) for (const RenderPagedOptionInfo& info : paged_option_info)
        if (strcmp(info.name, name) == 0) return &info;
    return nullptr;
}

bool render_paged_input_supported(const char* path) {
    const char* extension = path ? file_path_ext(path) : nullptr;
    if (!extension) return false;
    size_t length = strcspn(extension, "?#");
    // Markdown reaches the compositor through the same document loader as its browsing view.
    static const char* formats[] = {".html", ".htm", ".xhtml", ".xht", ".md", ".markdown", ".ls", ".fo", ".xslfo", ".rpd", ".pdf"};
    for (const char* format : formats)
        if (strlen(format) == length && strncmp(extension, format, length) == 0) return true;
    return false;
}

RenderPagedOptions render_paged_options_default() {
    RenderPagedOptions options = {}; options.preview = view_preview_options_default(); return options;
}

int render_paged_option_arity(const char* name) {
    const RenderPagedOptionInfo* info = paged_option_find(name);
    return info ? info->value ? 1 : 0 : -1;
}

bool render_output_parse_extent(const char* text, float* result, bool zero) {
    if (!text || !result) return false;
    double value = 0.0; const char* end = nullptr;
    if (!str_to_double(text, strlen(text), &value, &end) || *str_skip_ascii_space(end) ||
        !isfinite(value) || value > FLT_MAX || (zero ? value < 0.0 : value <= 0.0)) return false;
    *result = (float)value;
    return isfinite(*result) && (zero || *result > 0.0f);
}

static bool paged_option_index(const char* text, uint32_t* result, const char** end = nullptr) {
    if (!text) return false;
    text = str_skip_ascii_space(text);
    uint64_t value = 0; const char* tail = nullptr;
    if (*text < '0' || *text > '9' || !str_to_uint64(text, strlen(text), &value, &tail) || !value || value > UINT32_MAX ||
        (!end && *str_skip_ascii_space(tail))) return false;
    *result = static_cast<uint32_t>(value); if (end) *end = tail; return true;
}

bool render_paged_option_apply(RenderPagedOptions* options, const char* name, const char* value, const char** error) {
    if (error) *error = nullptr;
    auto failed = [&](const char* reason) { if (error) *error = reason; return false; };
    const RenderPagedOptionInfo* info = paged_option_find(name);
    if (!options || !info) return failed("unknown paged render option");
    if (info->value && !value) return failed("option requires a value");
    ViewPreviewOptions& preview = options->preview;
    switch (info->code) {
        case PAGED_OPT_IMPORT:
            if (!view_page_selection_text_valid(value) || !strcmp(value, "none"))
                return failed("expected all or positive source PDF page numbers/ranges such as 1,3-5");
            options->import_pages = lam::up(value); return true;
        case PAGED_OPT_IMPORT_LIMIT: {
            uint32_t limit = 0; if (!paged_option_index(value, &limit)) return failed("expected a positive source page budget");
            options->import_page_limit = limit; return true;
        }
        case PAGED_OPT_PAGES: case PAGED_OPT_EXPORT:
            if (!view_page_selection_text_valid(value)) return failed("expected all, none, or positive page numbers/ranges such as 1,3-5");
            (info->code == PAGED_OPT_PAGES ? options->preview_pages : options->export_pages) = lam::up(value); return true;
        case PAGED_OPT_THUMBNAIL: case PAGED_OPT_BOOK_PAGE: {
            uint32_t number = 0; if (!paged_option_index(value, &number)) return failed("expected a positive physical page number");
            if (info->code == PAGED_OPT_THUMBNAIL) options->thumbnail_page = number;
            else { preview.anchor_page = number; preview.arrangement = VIEW_PAGES_BOOK; }
            return true;
        }
        case PAGED_OPT_GRID: {
            uint32_t rows = 0, columns = 0; const char* end = nullptr;
            if (!paged_option_index(value, &rows, &end) || (*end != 'x' && *end != 'X') ||
                !paged_option_index(end + 1, &columns)) return failed("expected positive rows x columns, such as 2x2");
            preview.rows = rows; preview.columns = columns; preview.arrangement = VIEW_PAGES_GRID; return true;
        }
        case PAGED_OPT_FILL:
            if (strcmp(value, "row") && strcmp(value, "column")) return failed("expected row or column");
            preview.column_major = strcmp(value, "column") == 0; return true;
        case PAGED_OPT_GROUPS:
            if (strcmp(value, "vertical") && strcmp(value, "horizontal")) return failed("expected vertical or horizontal");
            preview.groups_horizontal = strcmp(value, "horizontal") == 0; return true;
        case PAGED_OPT_SCALE: case PAGED_OPT_PADDING: case PAGED_OPT_COLUMN_GAP: case PAGED_OPT_ROW_GAP: case PAGED_OPT_GROUP_GAP: {
            float number = 0.0f;
            if (!render_output_parse_extent(value, &number, info->code != PAGED_OPT_SCALE)) return failed("expected a finite positive scale or nonnegative pixel extent");
            float* destination = info->code == PAGED_OPT_SCALE ? &preview.scale : info->code == PAGED_OPT_PADDING ? &preview.padding :
                info->code == PAGED_OPT_COLUMN_GAP ? &preview.column_gap : info->code == PAGED_OPT_ROW_GAP ? &preview.row_gap : &preview.group_gap;
            *destination = number; return true;
        }
        case PAGED_OPT_BOOK: preview.arrangement = VIEW_PAGES_BOOK; return true;
        case PAGED_OPT_RIGHT_BINDING: preview.right_binding = true; return true;
        case PAGED_OPT_LOCAL_RESOURCES: options->block_remote_resources = true; return true;
    }
    return failed("unknown paged render option");
}

static bool render_export_session_begin_internal(
        RenderExportSession* session,
        int viewport_width, int viewport_height,
        int fallback_width, int fallback_height, float output_scale,
        float device_scale, bool raster_surface, bool print_media, bool paged,
        RenderExportDocumentLoader loader, void* request, UiContext* shared_ui = nullptr) {
    if (!session || !loader) return false;
    memset(session, 0, sizeof(*session));
    if (!shared_ui) {
        // Reserve the handoff before acquiring resources: close may run under OOM.
        session->deferred_owner = lam::own((RenderExportRetirement*)mem_calloc(
            1, sizeof(RenderExportRetirement), MEM_CAT_RENDER));
        if (!session->deferred_owner) return false;
        session->deferred_owner->owner_thread = pthread_self();
        if (!lambda_uv_host_lease_acquire()) {
            lam::free_owned(session->deferred_owner);
            log_error("export-retirement: shared loop is closing");
            return false;
        }
        session->deferred_owner->loop_lease = true;
        // Package layout can borrow the current evaluator without attaching it to the DOM.
        if (!radiant_export_runtime_acquire(&session->deferred_owner->borrowed_runtime)) {
            lambda_uv_host_lease_release();
            lam::free_owned(session->deferred_owner);
            log_error("export-retirement: caller runtime cannot accept a native borrower");
            return false;
        }
    }

    bool auto_width = viewport_width == 0;
    bool auto_height = viewport_height == 0;
    ViewEnvironment environment = view_environment_default(VIEW_PRESENTATION_PAGED);
    if (paged) {
        // The loader takes whole-pixel viewport extents; the secondary layout retains exact A4 geometry.
        fallback_width = (int)ceilf(environment.viewport_width); // INT_CAST_OK: legacy loader viewport argument, bounded A4 extent.
        fallback_height = (int)ceilf(environment.viewport_height); // INT_CAST_OK: legacy loader viewport argument, bounded A4 extent.
        if (viewport_width > 0) environment.viewport_width = (float)viewport_width;
        if (viewport_height > 0) environment.viewport_height = (float)viewport_height;
    }
    int layout_width = viewport_width > 0 ? viewport_width : fallback_width;
    int layout_height = viewport_height > 0 ? viewport_height : fallback_height;
    session->output_scale = output_scale > 0.0f ? output_scale : 1.0f;
    session->device_scale = device_scale > 0.0f ? device_scale : 1.0f;
    environment.device_scale = session->device_scale;
    session->raster_scale = session->output_scale * session->device_scale;
    session->viewport_width = viewport_width;
    session->viewport_height = viewport_height;
    session->auto_width = auto_width;
    session->auto_height = auto_height;
    session->print_media = print_media || paged;

    session->ui_context = lam::up(shared_ui);
    if (!shared_ui) {
        session->owned_ui_context = lam::own((UiContext*)mem_calloc(1, sizeof(UiContext), MEM_CAT_RENDER)); // OBJ_HEAP_OK: export session owns the headless UI context shell.
        session->ui_context = session->owned_ui_context.borrow();
    }
    if (!session->ui_context) {
        log_error("[EXPORT_SESSION] Failed to allocate headless UI context");
        render_export_session_finish(session);
        return false;
    }
    if (!shared_ui && ui_context_init(session->ui_context, true, session->device_scale) != 0) {
        log_error("[EXPORT_SESSION] Failed to initialize headless UI context");
        lam::free_owned(session->owned_ui_context);
        session->ui_context = nullptr;
        render_export_session_finish(session);
        return false;
    }
    if (!session->ui_context->ensure_browsing_session()) {
        log_error("export-session: failed to create browsing profile");
        render_export_session_finish(session);
        return false;
    }
    ui_context_set_device_scale(session->ui_context, session->device_scale, session->device_scale);
    session->ui_context->render_failed = false;
    // Only documents that actually request scene pixels acquire a graphics host.
    session->ui_context->export_native_graphics=true;
    int surface_width = raster_surface
        ? (int)(layout_width * session->raster_scale)
        : layout_width;
    int surface_height = raster_surface
        ? (int)(layout_height * session->raster_scale)
        : layout_height;
    ui_context_create_surface(session->ui_context, surface_width, surface_height);
    session->ui_context->window_width = surface_width;
    session->ui_context->window_height = surface_height;
    session->ui_context->viewport_width = layout_width;
    session->ui_context->viewport_height = layout_height;

    session->base_url = lam::own(get_current_dir());
    if (!session->base_url) {
        log_error("[EXPORT_SESSION] Could not resolve the current directory");
        render_export_session_finish(session);
        return false;
    }

    {
        // the session's UI context hosts the loader runtime for its document
        LayoutLoaderHostScope loader_host(session->ui_context);
        session->document = lam::up(loader(session, layout_width, layout_height, request));
    }
    if (!session->document) {
        log_error("[EXPORT_SESSION] Could not load export document");
        render_export_session_finish(session);
        return false;
    }

    // Every file exporter must lay out and measure the same scaled document before encoding.
    session->ui_context->document = session->document;
    // exports sample the same initial CSS animation timeline as headless layout.
    if (!radiant_document_ensure_state(session->document, "render_export_session")) {
        render_export_session_finish(session);
        return false;
    }
    if (session->document->services.cached_css_engine) {
        ((CssEngine*)session->document->services.cached_css_engine)->context.print_media = session->print_media;
    }
    session->document->viewport.output_scale = session->output_scale;
    ui_context_sync_document_raster_scale(session->ui_context,
                                          session->document);
    radiant_prepare_snapshot_resources(session->ui_context, session->document);
    process_document_font_faces(session->ui_context, session->document);
    if (paged) {
        // the page flow is laid out by the browsing engine through this host (design §1.3)
        environment.ui_context = lam::up(session->ui_context.get());
        session->paged_view = lam::up(view_tree_secondary_create(session->document, &environment));
        PagedLayoutOptions options = paged_layout_options_default();
        PagedLayoutDiagnostic diagnostic = {};
        TypesetStatus status = session->paged_view
            ? layout_secondary_view(session->paged_view, &options, &diagnostic) : TYPESET_OUT_OF_MEMORY;
        if (status != TYPESET_OK) {
            const char* reason = diagnostic.reason ? diagnostic.reason : "secondary view initialization failed";
            log_error("[EXPORT_PAGED] Composition failed: status=%u source=%llu page=%u reason=%s",
                (unsigned)status, (unsigned long long)diagnostic.source.expected_id, diagnostic.page_number,
                reason);
            // Export errors are user output and remain visible when diagnostic logging is disabled.
            fputs("Error: paged layout: ", stderr); fputs(reason, stderr); fputc('\n', stderr);
            render_paged_origin_error(diagnostic);
            render_export_session_finish(session);
            return false;
        }
        return true;
    }
    if (session->print_media && render_export_has_page_rule(session->document)) {
        // Query the existing page cascade before continuous layout so its content width
        // determines line breaking while the PDF MediaBox retains the full paper size.
        ViewTree* page_query = view_tree_secondary_create(session->document, &environment);
        ViewPageStyle page_style = {};
        ViewModelStatus status = page_query
            ? view_css_page_style(page_query, nullptr, 1, VIEW_PAGE_RIGHT, false, &page_style)
            : VIEW_MODEL_OUT_OF_MEMORY;
        if (page_query) view_tree_secondary_release(session->document, page_query);
        if (status != VIEW_MODEL_OK) {
            log_error("[EXPORT_PAGE_GEOMETRY] Could not resolve @page size and margins: status=%u",
                (unsigned)status);
            render_export_session_finish(session);
            return false;
        }
        session->has_page_geometry = true;
        session->page_width = page_style.width;
        session->page_height = page_style.height;
        session->page_content_x = page_style.content_rect.x;
        session->page_content_y = page_style.content_rect.y;
        session->ui_context->viewport_width = (int)ceilf(page_style.content_rect.width); // INT_CAST_OK: legacy viewport stores integral CSS pixels.
        session->ui_context->viewport_height = (int)ceilf(page_style.content_rect.height); // INT_CAST_OK: legacy viewport stores integral CSS pixels.
        ui_context_create_surface(session->ui_context,
            session->ui_context->viewport_width, session->ui_context->viewport_height);
        session->ui_context->window_width = session->ui_context->viewport_width;
        session->ui_context->window_height = session->ui_context->viewport_height;
        CssEngine* engine = (CssEngine*)session->document->services.cached_css_engine;
        css_engine_set_viewport(engine, page_style.content_rect.width,
            page_style.content_rect.height);
    }
    if (!layout_update_document(session->ui_context, session->document) &&
            session->ui_context->preview_first_viewport) {
        render_export_session_finish(session);
        return false;
    }
    DomDocument* document = session->document;
    if (document->js.virtual_clock_enabled && document->js.post_load_settle_ms > 0.0 &&
        !document->js.runtime) {
        // script-free documents have no timer loop to prepare their selected CSS frame.
        double selected_time = (document->js.virtual_clock_ms +
            document->js.post_load_settle_ms) / 1000.0;
        radiant_tick_document_animations(document, selected_time);
        layout_update_document(session->ui_context, document);
    }

    session->content_width = session->has_page_geometry
        ? (int)ceilf(session->page_width) : layout_width; // INT_CAST_OK: legacy export extent stores integral CSS pixels.
    session->content_height = session->has_page_geometry
        ? (int)ceilf(session->page_height) : layout_height; // INT_CAST_OK: legacy export extent stores integral CSS pixels.
    render_export_refresh_bounds(session);

    if (!session->has_page_geometry && (auto_width || auto_height)) {
        log_info("[EXPORT_SESSION] Auto-sized output to %dx%d with content padding",
                 session->content_width, session->content_height);
    }
    return true;
}

// continuous export sessions start at zero. live exports seed the walk with the viewport instead.
void render_export_refresh_bounds(RenderExportSession* session) {
    if (!session || session->has_page_geometry || session->paged_view) return;
    DomDocument* doc = session->document;
    UiContext* ui = session->ui_context;
    ViewTree* tree = doc ? doc->view_tree.get() : nullptr;
    if (!ui || !tree || !tree->root) return;
    RenderExportMeasurement& previous = session->measurement;
    uint64_t version = doc_state_content_version(doc->state);
    if (previous.root == tree->root && previous.layout_count == tree->document_layout_count &&
        previous.layout_generation == tree->layout_generation && previous.content_version == version &&
        previous.mutation_epoch == doc->mutation_epoch && previous.style_epoch == doc->style_content_epoch &&
        previous.viewport_width == ui->viewport_width && previous.viewport_height == ui->viewport_height &&
        previous.auto_width == session->auto_width && previous.auto_height == session->auto_height) return;
    int width = 0, height = 0;
    render_export_padded_bounds(tree->root, &width, &height);
    session->content_width = session->auto_width ? width : max(width, ui->viewport_width);
    session->content_height = session->auto_height ? height : max(height, ui->viewport_height);
    previous = {tree->root, tree->document_layout_count, version, tree->layout_generation,
        doc->mutation_epoch, doc->style_content_epoch, (float)ui->viewport_width, (float)ui->viewport_height,
        session->auto_width, session->auto_height};
}

bool render_export_session_begin(RenderExportSession* session, const char* html_file,
                                 int viewport_width, int viewport_height,
                                 int fallback_width, int fallback_height, float output_scale,
                                 bool print_media, bool paged, float device_scale, bool execute_scripts) {
    RenderExportHtmlRequest request = {html_file, INPUT_RESOURCE_ALLOW_NETWORK, paged};
    request.defer_scripts = !execute_scripts;
    // explicit device environments select assets independently of vector export density (RSC6–RSC7).
    return render_export_session_begin_internal(session,
        viewport_width, viewport_height, fallback_width, fallback_height,
        output_scale, device_scale, false, print_media, paged,
        render_export_load_html_document, &request);
}

bool render_export_session_begin_source(RenderExportSession* session, const char* source,
        int viewport_width, int viewport_height, bool paged) {
    // source documents use the script-free loader and own their private layout edition.
    RenderExportSourceRequest request = {source, nullptr, true, false};
    return render_export_session_begin_internal(session, viewport_width, viewport_height,
        viewport_width, viewport_height, 1.0f, 1.0f, false, true, paged,
        render_export_load_html_source, &request);
}

bool render_export_session_begin_raster(RenderExportSession* session,
                                        const char* html_file,
                                        int viewport_width, int viewport_height,
                                        float output_scale, float device_scale) {
    RenderExportHtmlRequest request = {html_file};
    return render_export_session_begin_internal(session,
        viewport_width, viewport_height, 1200, 800, output_scale,
        device_scale, true, false, false, render_export_load_html_document, &request);
}

bool render_export_session_begin_document_transform(RenderExportSession* session,
        const char* document_file, const LambdaDocumentTransformConfig* transform,
        const LambdaDocumentTransformOption* options, int option_count,
        int viewport_width, int viewport_height, int fallback_width,
        int fallback_height, float output_scale, float device_scale, bool raster_surface,
        bool paged, bool print_media) {
    RenderExportTransformRequest request = {document_file, transform, options, option_count};
    return render_export_session_begin_internal(session,
        viewport_width, viewport_height, fallback_width, fallback_height, output_scale,
        device_scale, raster_surface, print_media, paged,
        render_export_load_transform_document, &request);
}

static bool render_export_session_end_mode(RenderExportSession* session, bool wait_for_tasks,
                                           RenderExportRetirement* owner) {
    if (!session) return true;
    if (owner && !pthread_equal(owner->owner_thread, pthread_self())) {
        log_error("export-retirement: close requested on a different owner thread");
        return false;
    }
    // Destruction callbacks cannot transfer an owner that the outer close still uses.
    if (session->closing) return false;
    session->closing = true;
    if (!session->ui_closed) {
        if (session->owned_ui_context && !session->owned_ui_context->destroy(wait_for_tasks)) {
            // A partially retired context still owns its document and base URL.
            session->document = session->owned_ui_context->document;
            session->paged_view = session->owned_ui_context->paged_view;
            session->closing = false;
            return false;
        }
        session->ui_closed = true;
    }
    if (owner && owner->borrowed_runtime) {
        if (!radiant_export_runtime_release(owner->borrowed_runtime)) {
            session->closing = false;
            return false;
        }
        owner->borrowed_runtime = nullptr;
    }
    if (session->base_url) {
        url_destroy(session->base_url);
        session->base_url = nullptr;
    }
    if (session->owned_ui_context) {
        lam::free_owned(session->owned_ui_context);
    }
    bool loop_lease = session->deferred_owner && session->deferred_owner->loop_lease;
    lam::free_owned(session->deferred_owner);
    if (loop_lease && !lambda_uv_host_lease_release())
        log_error("export-retirement: shared loop lease was lost");
    session->ui_context = nullptr;
    session->document = nullptr;
    session->paged_view = nullptr;
    session->closing = false;
    return true;
}

bool render_export_session_end(RenderExportSession* session) {
    return render_export_session_end_mode(session, true,
        session ? session->deferred_owner.get() : nullptr);
}

bool render_export_session_finish(RenderExportSession* session) {
    if (session && session->closing) return false;
    if (render_export_session_end_mode(session, false,
            session ? session->deferred_owner.get() : nullptr)) return true;
    RenderExportRetirement* owner = session->deferred_owner.get();
    if (!owner) {
        log_error("export-retirement: no reserved owner for refused cleanup");
        return false;
    }
    if (!pthread_equal(owner->owner_thread, pthread_self())) return false;
    // Transfer the shell as well as its URL; the caller's stack can now unwind.
    owner->session = *session;
    owner->session.deferred_owner = nullptr;
    owner->next = pending_export_retirements;
    pending_export_retirements = owner;
    memset(session, 0, sizeof(*session));
    log_warn("export-retirement: cleanup deferred to an owner-thread boundary");
    return false;
}

size_t render_export_pending_count() {
    size_t count = 0;
    for (RenderExportRetirement* owner = pending_export_retirements; owner; owner = owner->next) count++;
    return count;
}

bool render_export_retire_pending() {
    // A callback may enqueue another retirement, but may not reenter this walk.
    if (draining_export_retirements || lambda_uv_is_running() ||
            radiant_export_runtime_retirement_blocked()) return false;
    draining_export_retirements = true;
    RenderExportRetirement* owner = pending_export_retirements;
    pending_export_retirements = nullptr;
    while (owner) {
        RenderExportRetirement* next = owner->next;
        if (render_export_session_end_mode(&owner->session, false, owner)) {
            if (owner->loop_lease && !lambda_uv_host_lease_release())
                log_error("export-retirement: shared loop lease was lost");
            mem_free(owner);
        } else {
            owner->next = pending_export_retirements;
            pending_export_retirements = owner;
        }
        owner = next;
    }
    draining_export_retirements = false;
    return pending_export_retirements == nullptr;
}

void render_paged_window_scroll(UiContext* ui, float x, float y) {
    if (!ui || !ui->paged_view || !ui->paged_view->model->committed) return;
    RdtLogicalRect bounds = ui->paged_view->model->root->rect;
    ui->paged_scroll_x = fmaxf(0.0f, fminf(x, bounds.width - ui->viewport_width));
    ui->paged_scroll_y = fmaxf(0.0f, fminf(y, bounds.height - ui->viewport_height));
    if (ui->document && ui->document->state) doc_state_mark_dirty(ui->document->state);
}

bool render_paged_window_compose(UiContext* ui) {
    if (!ui || !ui->document || !ui->paged_options) return false;
    DomDocument* doc = ui->document;
    ViewEnvironment environment = view_environment_default(VIEW_PRESENTATION_PAGED);
    environment.device_scale = ui->device_scale;
    environment.ui_context = lam::up(ui);
    ViewTree* tree = view_tree_secondary_create(doc, &environment);
    PagedLayoutOptions layout = paged_layout_options_default();
    layout.right_binding = ui->paged_options->preview.right_binding;
    PagedLayoutDiagnostic diagnostic = {};
    bool ok = tree && layout_secondary_view(tree, &layout, &diagnostic) == TYPESET_OK;
    Pool* pool = ok ? mem_pool_create((MemContext*)doc->services.mem_ctx,
        MEM_ROLE_RENDER, "render.window.page.selection") : nullptr;
    ViewPageSelection selection = {};
    ViewModelStatus status = pool ? view_page_selection_parse(pool,
        ui->paged_options->preview_pages, &selection) : VIEW_MODEL_OUT_OF_MEMORY;
    if (status == VIEW_MODEL_OK) status = view_tree_preview_arrange(tree, &selection, &ui->paged_options->preview);
    if (pool) pool_destroy(pool);
    if (!ok || status != VIEW_MODEL_OK) {
        const char* reason = !ok && diagnostic.reason ? diagnostic.reason
            : "invalid page selection, preview geometry, or allocation failure";
        log_error("paged window: composition failed: %s", reason);
        fprintf(stderr, "view --paged: %s\n", reason); // PRINTF_OK: user-facing layout diagnostic.
        render_paged_origin_error(diagnostic);
        if (tree) view_tree_secondary_release(doc, tree);
        return false;
    }
    // publish after composition succeeds; the registry owns edition allocations (D5.5.1).
    if (ui->paged_view) view_tree_secondary_release(doc, ui->paged_view);
    ui->paged_view = lam::up(tree);
    render_paged_window_scroll(ui, ui->paged_scroll_x, ui->paged_scroll_y);
    log_notice("paged window: composed %zu physical pages", tree->model->page_count);
    return true;
}

bool preview_paged_options(const char* path, RenderPagedOptions* options) {
    const char* ext = file_path_ext(path);
    bool pdf = str_ieq_cstr(ext, ".pdf");
    if (!pdf && !str_ieq_cstr(ext, ".fo") && !str_ieq_cstr(ext, ".xslfo") &&
        !str_ieq_cstr(ext, ".rpd")) return false;
    *options = render_paged_options_default();
    options->preview_pages = lam::up("1");
    if (pdf) {
        options->import_pages = lam::up("1");
        options->import_page_limit = 1;
    }
    options->block_remote_resources = true;
    return true;
}

static bool save_fitted_thumbnail(ImageSurface* source, const char* output, int width, int height) {
    if (!source || source->width > width || source->height > height) return false;
    if (source->width == width && source->height == height)
        return render_output_save_surface(source, output, RENDER_OUTPUT_PNG, 0, true);
    ImageSurface* canvas = image_surface_create(width, height);
    if (!canvas) return false;
    memset(canvas->pixels, 0xFF, (size_t)canvas->pitch * height);
    int x = (width - source->width) / 2, y = (height - source->height) / 2;
    for (int row = 0; row < source->height; row++) {
        auto* dst = (uint8_t*)canvas->pixels + (size_t)(row + y) * canvas->pitch + x * 4;
        auto* src = (const uint8_t*)source->pixels + (size_t)row * source->pitch;
        memcpy(dst, src, (size_t)source->width * 4);
    }
    bool ok = render_output_save_surface(canvas, output, RENDER_OUTPUT_PNG, 0, true);
    image_surface_destroy(canvas);
    return ok;
}

bool render_document_thumbnail(const char* path, const char* output, int width, int height) {
    // layout flowing content at a reading width, then fit its viewport into the output box.
    constexpr int layout_width = 1200, layout_height = 800;
    constexpr int64_t pixel_limit = 32 * 1024 * 1024;
    if (!path || !output || width <= 0 || height <= 0 || (int64_t)width * height > pixel_limit)
        return false;
    RenderPagedOptions pages;
    bool paged = preview_paged_options(path, &pages);
    RenderExportPreviewRequest request = {path, paged ? &pages : nullptr};
    float scale = fminf((float)width / layout_width, (float)height / layout_height);
    RenderExportSession session = {};
    if (!render_export_session_begin_internal(&session, layout_width, layout_height,
            layout_width, layout_height, scale, 1.0f, false, paged, paged,
            render_export_load_preview, &request)) return false;

    bool ok = false;
    if (paged) {
        ViewPageBox* page = render_secondary_page(session.paged_view, 1);
        if (page && page->node.rect.width > 0 && page->node.rect.height > 0) {
            float density = fminf(width / page->node.rect.width, height / page->node.rect.height);
            // keep ceil-rounded page rasterization inside the caller's pixel box.
            ImageSurface* surface = render_secondary_page_snapshot(session.paged_view, 1,
                nextafterf(density, 0.0f));
            ok = save_fitted_thumbnail(surface, output, width, height);
            if (surface) image_surface_destroy(surface);
        }
    } else {
        UiContext* ui = session.ui_context;
        int fitted_width = (int)fmaxf(1.0f, floorf(layout_width * scale)); // INT_CAST_OK: raster pixel count.
        int fitted_height = (int)fmaxf(1.0f, floorf(layout_height * scale)); // INT_CAST_OK: raster pixel count.
        ui_context_create_surface(ui, fitted_width, fitted_height);
        RenderOutputTarget target;
        render_output_target_init(&target, RENDER_OUTPUT_PNG, nullptr);
        render_output_target_apply_session(&target, &session);
        target.surface = lam::up(ui->surface);
        target.coarse_text = true;
        ok = ui->surface && session.document->view_tree &&
            render_output_render_view_tree_to_target(ui, session.document->view_tree, &target) == 0 && !ui->render_failed;
        DomElement* root = session.document->root;
        // a failed native projection can leave a usable page surface without a model frame.
        if (ok && root && root->tag_id == MARKUP_NAME_SCENE3D)
            ok = scene3d_external_image(root, nullptr, nullptr, nullptr, nullptr);
        if (ok) ok = save_fitted_thumbnail(ui->surface, output, width, height);
    }
    bool closed = render_export_session_finish(&session);
    return ok && closed;
}

static int render_output_paged_file(RenderOutputTarget* target,
        RenderExportDocumentLoader loader, void* request) {
    auto failed = [](const char* reason) {
        log_error("[EXPORT_PAGED] File output failed: %s", reason);
        fputs("Error: paged output: ", stderr); fputs(reason, stderr); fputc('\n', stderr);
        return 1;
    };
    if (!isfinite(target->output_scale) || target->output_scale <= 0.0f ||
        !isfinite(target->device_scale) || target->device_scale <= 0.0f ||
        !isfinite(target->output_scale * target->device_scale)) return failed("invalid output density");
    RenderPagedOptions options = target->paged_options ? *target->paged_options : render_paged_options_default();
    if (options.export_pages && target->kind != RENDER_OUTPUT_PDF)
        return failed("--export-pages requires PDF output");
    if (options.thumbnail_page && target->kind == RENDER_OUTPUT_PDF)
        return failed("--thumbnail-page requires PNG, JPEG or SVG output");
    if (target->kind == RENDER_OUTPUT_SCREEN) return failed("file output requires an encoder");
    RenderExportSession session = {};
    if (!render_export_session_begin_internal(&session, target->viewport_width, target->viewport_height,
        800, 1200, target->output_scale, target->device_scale, false, true, true, loader, request)) return 1;
    // selection buffers live through this synchronous job; the committed view retains only placements.
    Pool* pool = mem_pool_create((MemContext*)session.document->services.mem_ctx,
        MEM_ROLE_RENDER, "render.paged.selection");
    ViewPageSelection preview = {}, exporting = {};
    ViewModelStatus status = pool ? view_page_selection_parse(pool, options.preview_pages, &preview) : VIEW_MODEL_OUT_OF_MEMORY;
    if (status == VIEW_MODEL_OK) status = view_page_selection_parse(pool, options.export_pages, &exporting);
    if (status == VIEW_MODEL_OK) status = view_tree_preview_arrange(session.paged_view, &preview, &options.preview);
    bool ok = false;
    const char* error = "encoding failed, output bounds are empty/too large, or the output file cannot be written";
    if (status != VIEW_MODEL_OK) error = status == VIEW_MODEL_INVALID_PAGE_RANGE
        ? "invalid page selection or book anchor for this document" : "invalid preview geometry or selection allocation failed";
    else if (options.thumbnail_page > session.paged_view->model->page_count)
        error = "thumbnail page is outside this document";
    else if (target->kind == RENDER_OUTPUT_PDF) {
        // physical pages bypass preview transforms and filters; selection is explicit and ordered by source page.
        ok = render_secondary_view_to_pdf(session.paged_view, target->output_file, &exporting, session.ui_context);
    } else if (target->kind == RENDER_OUTPUT_SVG) {
        ok = render_secondary_view_to_svg(session.paged_view, target->output_file,
            target->output_scale, options.thumbnail_page);
    } else {
        ImageSurface* surface = options.thumbnail_page
            ? render_secondary_page_snapshot(session.paged_view, options.thumbnail_page, session.raster_scale)
            : render_secondary_view_snapshot(session.paged_view, session.raster_scale);
        if (surface) {
            if (target->kind == RENDER_OUTPUT_JPEG) ok = save_surface_to_jpeg(surface, target->output_file, target->jpeg_quality);
            else {
                StrBuf* png = render_encode_surface_png(surface);
                if (png) { ok = write_binary_file(target->output_file, png->str, png->length) == 0; strbuf_free(png); }
            }
            image_surface_destroy(surface);
        }
    }
    if (pool) mem_pool_destroy(pool);
    render_export_session_finish(&session);
    return ok ? 0 : failed(error);
}

static int render_output_render_html_file_to_target(const char* html_file,
                                                    RenderOutputTarget* target) {
    if (!html_file || !target || !target->output_file) {
        log_error("render_output_render_html_file_to_target: invalid file render job");
        return 1;
    }
    if (target->paged) {
        RenderExportHtmlRequest request = {html_file, target->paged_options && target->paged_options->block_remote_resources
            ? INPUT_RESOURCE_LOCAL_ONLY : INPUT_RESOURCE_ALLOW_NETWORK, true, target->paged_options};
        return render_output_paged_file(target, render_export_load_html_document, &request);
    }

    float output_scale = target->output_scale > 0 ? target->output_scale : 1.0f;
    float device_scale = target->device_scale > 0 ? target->device_scale : 1.0f;
    int viewport_width = target->viewport_width;
    int viewport_height = target->viewport_height;
    if (target->kind == RENDER_OUTPUT_PDF || target->kind == RENDER_OUTPUT_SVG) {
        RenderProfiler profiler;
        render_profiler_reset(&profiler);
        RenderPathTrace trace = {};
        trace.target = lam::up(render_output_path_trace_target(target->kind));
        trace.replay_mode = lam::up("file_export");
        trace.backend_name = trace.target;
        trace.display_list_recorded = false;
        trace.paint_ir_enabled = false;
        trace.surface_width = viewport_width;
        trace.surface_height = viewport_height;
        render_profiler_emit_path_trace(&profiler, nullptr, nullptr, &trace);
    }

    switch (target->kind) {
        case RENDER_OUTPUT_PDF:
            return render_html_to_pdf(html_file, target->output_file,
                                      viewport_width, viewport_height, output_scale, target->paged, device_scale);
        case RENDER_OUTPUT_SVG:
            return render_html_to_svg(html_file, target->output_file,
                                      viewport_width, viewport_height, output_scale, device_scale);
        case RENDER_OUTPUT_PNG:
        case RENDER_OUTPUT_TILED_PNG:
            return render_html_to_png(html_file, target->output_file,
                                      viewport_width, viewport_height, output_scale, device_scale);
        case RENDER_OUTPUT_JPEG:
            return render_html_to_jpeg(html_file, target->output_file,
                                       target->jpeg_quality > 0 ? target->jpeg_quality : 85,
                                       viewport_width, viewport_height, output_scale, device_scale);
        case RENDER_OUTPUT_SCREEN:
            log_error("render_output_render_html_file_to_target: screen target needs a UiContext");
            return 1;
    }

    log_error("render_output_render_html_file_to_target: unknown output target kind %d", target->kind);
    return 1;
}

static int render_export_session_to_target(RenderExportSession* session, RenderOutputTarget* target) {
    switch (target->kind) {
        case RENDER_OUTPUT_PNG: return render_export_session_to_png(session, target->output_file, target->transparent_background);
        case RENDER_OUTPUT_JPEG: return render_export_session_to_jpeg(session, target->output_file, target->jpeg_quality);
        case RENDER_OUTPUT_SVG: return render_export_session_to_svg(session, target->output_file);
        case RENDER_OUTPUT_PDF: return render_export_session_to_pdf(session, target->output_file);
        default: return 1;
    }
}

int render_batch_export(UiContext* ui, const char* source, const char* filename,
        float viewport_width, float viewport_height, float device_scale) {
    if (!ui || !source || !filename) return 1;
    RenderOutputTarget target;
    render_output_target_init(&target, render_output_kind_from_file(filename), filename);
    bool raster = target.kind == RENDER_OUTPUT_PNG || target.kind == RENDER_OUTPUT_JPEG;
    bool pdf = target.kind == RENDER_OUTPUT_PDF;
    RenderExportHtmlRequest request = {source, INPUT_RESOURCE_ALLOW_NETWORK, false};
    RenderExportSession session = {};
    // share only the host; each job uses the ordinary format's media and layout defaults.
    if (!render_export_session_begin_internal(&session,
            (int)viewport_width, (int)viewport_height, // INT_CAST_OK: existing CLI viewport contract uses whole CSS pixels.
            pdf ? 800 : 1200, pdf ? 1200 : 800, 1, device_scale, raster, pdf, false,
            render_export_load_html_document, &request, ui)) return 1;
    int result = render_export_session_to_target(&session, &target);
    render_export_session_finish(&session);
    return result;
}

int render_html_source_to_output_target(const char* html_source, RenderOutputTarget* target,
        const char* base_url, bool block_remote_resources, bool xhtml) {
    if (!html_source || !target || !target->output_file || target->kind == RENDER_OUTPUT_SCREEN) return 1;
    RenderExportSourceRequest request = {html_source, base_url, block_remote_resources, xhtml};
    if (target->paged) return render_output_paged_file(target, render_export_load_html_source, &request);
    bool raster = target->kind == RENDER_OUTPUT_PNG || target->kind == RENDER_OUTPUT_JPEG;
    RenderExportSession session = {};
    if (!render_export_session_begin_internal(&session, target->viewport_width, target->viewport_height,
        800, 600, target->output_scale, target->device_scale, raster, target->kind == RENDER_OUTPUT_PDF,
        false, render_export_load_html_source, &request)) return 1;
    int result = render_export_session_to_target(&session, target);
    render_export_session_finish(&session);
    return result;
}

static int render_output_render_document_transform_to_target(const char* document_file,
        const LambdaDocumentTransformConfig* transform,
        const LambdaDocumentTransformOption* options, int option_count,
        RenderOutputTarget* target) {
    if (!document_file || !transform || !target || !target->output_file) {
        log_error("render document transform: invalid export job");
        return 1;
    }
    if (target->paged) {
        RenderExportTransformRequest request = {document_file, transform, options, option_count,
            target->paged_options && target->paged_options->block_remote_resources
                ? INPUT_RESOURCE_LOCAL_ONLY : INPUT_RESOURCE_ALLOW_NETWORK};
        return render_output_paged_file(target, render_export_load_transform_document, &request);
    }

    float output_scale = target->output_scale > 0 ? target->output_scale : 1.0f;
    float device_scale = target->device_scale > 0 ? target->device_scale : 1.0f;
    int viewport_width = target->viewport_width;
    int viewport_height = target->viewport_height;
    switch (target->kind) {
        case RENDER_OUTPUT_PDF:
            return render_document_transform_to_pdf(document_file, transform, options,
                option_count, target->output_file, viewport_width, viewport_height, output_scale, target->paged, device_scale);
        case RENDER_OUTPUT_SVG:
            return render_document_transform_to_svg(document_file, transform, options,
                option_count, target->output_file, viewport_width, viewport_height, output_scale, device_scale);
        case RENDER_OUTPUT_PNG:
        case RENDER_OUTPUT_TILED_PNG:
            return render_document_transform_to_png(document_file, transform, options,
                option_count, target->output_file, viewport_width, viewport_height,
                output_scale, device_scale);
        case RENDER_OUTPUT_JPEG:
            return render_document_transform_to_jpeg(document_file, transform, options,
                option_count, target->output_file,
                target->jpeg_quality > 0 ? target->jpeg_quality : 85,
                viewport_width, viewport_height, output_scale, device_scale);
        case RENDER_OUTPUT_SCREEN:
            log_error("render document transform: screen target needs a UiContext");
            return 1;
    }

    log_error("render document transform: unknown output target kind %d", target->kind);
    return 1;
}

int render_html_to_output_target(const char* html_file, const char* output_file,
                                 int viewport_width, int viewport_height,
                                 float output_scale, float device_scale,
                                 int jpeg_quality, bool paged, const RenderPagedOptions* paged_options) {
    RenderOutputTarget target;
    render_output_target_init(&target, render_output_kind_from_file(output_file), output_file);
    target.viewport_width = viewport_width;
    target.viewport_height = viewport_height;
    target.output_scale = output_scale;
    target.device_scale = device_scale;
    target.jpeg_quality = jpeg_quality > 0 ? jpeg_quality : 85;
    target.paged = paged;
    target.paged_options = lam::up(paged_options);
    return render_output_render_html_file_to_target(html_file, &target);
}

int render_document_transform_to_output_target(const char* document_file,
        const LambdaDocumentTransformConfig* transform,
        const LambdaDocumentTransformOption* options, int option_count,
        const char* output_file, int viewport_width, int viewport_height,
        float output_scale, float device_scale, int jpeg_quality, bool paged,
        const RenderPagedOptions* paged_options) {
    RenderOutputTarget target;
    render_output_target_init(&target, render_output_kind_from_file(output_file), output_file);
    target.viewport_width = viewport_width;
    target.viewport_height = viewport_height;
    target.output_scale = output_scale;
    target.device_scale = device_scale;
    target.jpeg_quality = jpeg_quality > 0 ? jpeg_quality : 85;
    target.paged = paged;
    target.paged_options = lam::up(paged_options);
    return render_output_render_document_transform_to_target(document_file, transform, options,
        option_count, &target);
}

void render_html_doc(UiContext* uicon, ViewTree* view_tree, const char* output_file) {
    if (uicon && uicon->paged_options && !output_file) {
        render_paged_window(uicon);
        return;
    }
    RenderOutputTarget target;
    render_output_target_init(&target, render_output_kind_from_file(output_file), output_file);
    target.surface = lam::up(uicon ? uicon->surface : nullptr);
    if (target.kind == RENDER_OUTPUT_PDF || target.kind == RENDER_OUTPUT_SVG) {
        log_error("render_html_doc: PDF/SVG require render_output_render_html_file_to_target");
        return;
    }
    if (render_output_render_view_tree_to_target(uicon, view_tree, &target) != 0 && uicon)
        uicon->render_failed = true;
}
