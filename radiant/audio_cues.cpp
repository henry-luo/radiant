#include "audio_cues.hpp"
#include "lib/mem.h"
#include <math.h>
#include <string.h>

struct AudioCueTrack { uint64_t identity; AudioPlayerLease lease; unsigned pending; };
struct AudioCueEntry {
    AudioCueRow row;
    AudioPlayerLease prepared;
    AudioCueTrack* track;
    unsigned position; // one-based heap index, zero for held or retired readers
    bool used;
};
struct AudioCueQueue {
    AudioSubmixId submix;
    AudioCueTrack tracks[AUDIO_BUS_VOICES];
    AudioCueEntry entries[AUDIO_CUE_LIVE_LIMIT];
    AudioCueEntry* heap[AUDIO_CUE_LIVE_LIMIT];
    unsigned available[AUDIO_CUE_LIVE_LIMIT];
    unsigned heap_count, free_count, scene_count, retiring;
    AudioCueRow history[AUDIO_CUE_HISTORY];
    AudioCueCommand last[AUDIO_CUE_BATCH];
    uint64_t receipt[AUDIO_CUE_BATCH];
    uint64_t epoch, sequence, next_id, history_dropped, anchor_frame;
    double anchor_scene, scale;
    unsigned history_start, history_count, last_count;
    bool paused, anchored;
};
const char* audio_cue_status_name(AudioCueStatus status) {
    static const char* names[] = {"pending", "applied", "dropped_late", "cancelled", "device_lost", "dropped_busy", "invalid_transport"};
    return status <= AUDIO_CUE_INVALID ? names[status] : "invalid";
}
const char* audio_cue_op_name(AudioCueOp op) {
    static const char* names[] = {"play", "pause", "resume", "stop"};
    return op <= AUDIO_CUE_STOP ? names[op] : "invalid";
}
static AudioCueTrack* cue_track(AudioCueQueue* queue, uint64_t identity) {
    for (auto& track : queue->tracks) if (track.identity == identity) return &track;
    return nullptr;
}
static bool cue_equal(const AudioCueCommand& a, const AudioCueCommand& b) {
    return !strcmp(a.source, b.source) && a.identity == b.identity && a.clip == b.clip && a.frame == b.frame &&
        a.seconds == b.seconds && a.op == b.op && a.late == b.late && a.scene == b.scene;
}
static bool cue_deadline(AudioCueQueue* queue, const AudioCueCommand& command, uint64_t* frame, bool* held) {
    *held = false;
    if (!command.scene) { *frame = command.frame; return *frame != UINT64_MAX; }
    if (!queue->anchored || !isfinite(command.seconds) || command.seconds < 0) return false;
    if (command.seconds <= queue->anchor_scene) { *frame = queue->anchor_frame; return true; }
    if (queue->paused || queue->scale == 0) { *frame = UINT64_MAX; *held = true; return true; }
    double delta = ceil((command.seconds - queue->anchor_scene) * AUDIO_BUS_RATE / queue->scale);
    if (!isfinite(delta) || delta >= (long double)(UINT64_MAX - queue->anchor_frame)) return false;
    *frame = queue->anchor_frame + (uint64_t)delta; return true;
}
static bool cue_past(AudioCueQueue* queue, const AudioCueCommand& command, uint64_t frame, bool held, uint64_t clock) {
    return !held && (frame < clock || (command.scene && command.seconds < queue->anchor_scene));
}
// deadlines are ordered by sample, then admission ID. Held scene cues stay
// outside the heap until the next clock mapping makes them eligible.
static bool earlier(const AudioCueEntry* a, const AudioCueEntry* b) {
    return a->row.requested < b->row.requested ||
        (a->row.requested == b->row.requested && a->row.id < b->row.id);
}
static void heap_place(AudioCueQueue* q, unsigned i, AudioCueEntry* item) {
    q->heap[i] = item; item->position = i + 1;
}
static void heap_repair(AudioCueQueue* q, unsigned i, AudioCueEntry* item) {
    while (i && earlier(item, q->heap[(i - 1) / 2])) {
        unsigned parent = (i - 1) / 2;
        heap_place(q, i, q->heap[parent]); i = parent;
    }
    while (i * 2 + 1 < q->heap_count) {
        unsigned child = i * 2 + 1;
        if (child + 1 < q->heap_count && earlier(q->heap[child + 1], q->heap[child])) child++;
        if (!earlier(q->heap[child], item)) break;
        heap_place(q, i, q->heap[child]); i = child;
    }
    heap_place(q, i, item);
}
static void heap_remove(AudioCueQueue* q, AudioCueEntry* entry) {
    if (!entry->position) return;
    unsigned i = entry->position - 1;
    entry->position = 0;
    if (i != --q->heap_count) heap_repair(q, i, q->heap[q->heap_count]);
}
static void cue_release(AudioCueQueue* queue, AudioCueEntry* entry) {
    queue->available[queue->free_count++] = (unsigned)(entry - queue->entries);
    *entry = {};
}
static void cue_finish(AudioCueQueue* queue, AudioCueEntry* entry, AudioCueStatus status, uint64_t clock) {
    heap_remove(queue, entry);
    if (entry->row.command.scene) queue->scene_count--;
    entry->track->pending--;
    entry->row.status = status; entry->row.actual = clock;
    unsigned index = (queue->history_start + queue->history_count) % AUDIO_CUE_HISTORY;
    queue->history[index] = entry->row;
    if (queue->history_count < AUDIO_CUE_HISTORY) queue->history_count++;
    else { queue->history_start = (queue->history_start + 1) % AUDIO_CUE_HISTORY; queue->history_dropped++; }
    // prepared readers now own displaced PCM; only the main-thread collector closes them.
    if (!entry->prepared.token) cue_release(queue, entry);
    else queue->retiring++;
}
uint64_t audio_cues_next_locked(AudioCueQueue* queue) {
    return queue->heap_count ? queue->heap[0]->row.requested : UINT64_MAX;
}
bool audio_cues_scene_work_locked(AudioCueQueue* queue) { return queue->scene_count != 0; }
bool audio_cues_output_locked(AudioCueQueue* queue, const AudioCueCommand* commands, unsigned count, uint64_t clock) {
    for (unsigned i = 0; i < count; i++) {
        uint64_t frame; bool held;
        if (cue_deadline(queue, commands[i], &frame, &held) && !held && !(cue_past(queue, commands[i], frame, held, clock) && commands[i].late == AUDIO_CUE_DROP)) return true;
    }
    return false;
}
static void cue_apply(void* owner, uint64_t clock) {
    auto* queue = (AudioCueQueue*)owner;
    while (queue->heap_count && queue->heap[0]->row.requested <= clock) {
        auto* due = queue->heap[0];
        auto* track = due->track;
        AudioCueStatus status = AUDIO_CUE_INVALID;
        if (track && track->lease.player && track->lease.voice) {
            auto& lease = track->lease;
            if (!audio_voice_try_lock(lease.voice)) status = AUDIO_CUE_BUSY;
            else {
                status = AUDIO_CUE_APPLIED;
                switch (due->row.command.op) {
                case AUDIO_CUE_PLAY:
                    if (!due->prepared.player) status = AUDIO_CUE_INVALID;
                    else { rdt_audio_replace(lease.player, due->prepared.player); audio_voice_set_active_locked(lease.voice, true); }
                    break;
                case AUDIO_CUE_PAUSE: rdt_audio_pause(lease.player); audio_voice_set_active_locked(lease.voice, false); break;
                case AUDIO_CUE_RESUME: {
                    RdtAudioInfo info = {}; rdt_audio_info(lease.player, &info);
                    if (info.state != RDT_AUDIO_PAUSED || !rdt_audio_play(lease.player, (float)info.gain)) status = AUDIO_CUE_INVALID;
                    else audio_voice_set_active_locked(lease.voice, true);
                    break;
                }
                case AUDIO_CUE_STOP: rdt_audio_stop(lease.player); audio_voice_set_active_locked(lease.voice, false); break;
                }
                audio_voice_unlock(lease.voice);
            }
        }
        cue_finish(queue, due, status, clock);
    }
}
static uint64_t cue_next(void* owner) { return audio_cues_next_locked((AudioCueQueue*)owner); }
void audio_cues_apply_locked(AudioCueQueue* queue, uint64_t clock) { cue_apply(queue, clock); }
static void cue_after(void* owner, uint64_t) {
    auto* queue = (AudioCueQueue*)owner;
    for (auto& track : queue->tracks) if (track.lease.player && track.lease.voice && rdt_audio_state(track.lease.player) != RDT_AUDIO_PLAYING)
        audio_voice_set_active_locked(track.lease.voice, false);
}
static void cue_lost(void* owner, uint64_t clock) {
    auto* queue = (AudioCueQueue*)owner;
    for (auto& entry : queue->entries) if (entry.used && entry.row.status == AUDIO_CUE_PENDING) cue_finish(queue, &entry, AUDIO_CUE_LOST, clock);
}
AudioCueQueue* audio_cues_create(AudioSubmixId submix, uint64_t epoch) {
    auto* queue = (AudioCueQueue*)mem_calloc(1, sizeof(AudioCueQueue), MEM_CAT_RENDER);
    if (!queue) return nullptr;
    for (unsigned i = AUDIO_CUE_LIVE_LIMIT; i; i--) queue->available[queue->free_count++] = i - 1;
    queue->submix = submix; queue->epoch = epoch; queue->next_id = 1;
    AudioSampleDriver driver{queue, cue_apply, cue_next, cue_after, cue_lost};
    if (!audio_submix_bind_driver(submix, driver)) { mem_free(queue); return nullptr; }
    return queue;
}
void audio_cues_destroy(AudioCueQueue* queue) {
    if (!queue) return;
    audio_submix_unbind_driver(queue->submix, queue); mem_free(queue);
}
const char* audio_cues_check_locked(AudioCueQueue* queue, uint64_t epoch, uint64_t sequence,
    const AudioCueCommand* commands, unsigned count, uint64_t clock, bool* duplicate) {
    *duplicate = false;
    if (!queue || !epoch || epoch != queue->epoch || !sequence || !count || count > AUDIO_CUE_BATCH) return "audio cues: invalid epoch, sequence or batch size";
    if (sequence == queue->sequence) {
        if (count != queue->last_count) return "audio cues: changed retry payload";
        for (unsigned i = 0; i < count; i++) if (!cue_equal(commands[i], queue->last[i])) return "audio cues: changed retry payload";
        *duplicate = true; return nullptr;
    }
    if (queue->sequence == UINT64_MAX || sequence != queue->sequence + 1 || count > UINT64_MAX - queue->next_id)
        return "audio cues: stale sequence or exhausted identity";
    if (count > queue->free_count) return "audio cues: retained queue capacity exceeded";
    for (unsigned i = 0; i < count; i++) {
        uint64_t frame; bool held;
        if (!cue_deadline(queue, commands[i], &frame, &held)) return "audio cues: invalid or overflowing deadline";
        if (cue_past(queue, commands[i], frame, held, clock) && commands[i].late == AUDIO_CUE_REJECT) return "audio cues: deadline already passed";
    }
    return nullptr;
}
bool audio_cues_attach_locked(AudioCueQueue* queue, uint64_t source, const AudioPlayerLease& lease) {
    auto* track = cue_track(queue, source);
    if (!track) for (auto& empty : queue->tracks) if (!empty.identity) { track = &empty; break; }
    if (!track || !lease.player || !lease.voice) return false;
    track->identity = source; track->lease = lease; return true;
}
bool audio_cues_pending_locked(AudioCueQueue* queue, uint64_t token) {
    for (const auto& track : queue->tracks) if (track.lease.token == token) return track.pending != 0;
    for (const auto& entry : queue->entries)
        if (entry.used && entry.prepared.token == token && entry.row.status == AUDIO_CUE_PENDING) return true;
    return false;
}
void audio_cues_detach_locked(AudioCueQueue* queue, uint64_t token, uint64_t clock, AudioCueStatus reason) {
    AudioCueTrack* target = nullptr;
    for (auto& track : queue->tracks) if (track.lease.token == token) { target = &track; break; }
    for (auto& entry : queue->entries) if (entry.used) {
        bool bank = entry.prepared.token == token;
        if (bank) entry.prepared = {};
        if (entry.row.status == AUDIO_CUE_PENDING && (bank || (target && entry.track == target))) cue_finish(queue, &entry, reason, clock);
        else if (bank) { queue->retiring--; cue_release(queue, &entry); }
    }
    if (target) *target = {};
}
const char* audio_cues_commit_locked(AudioCueQueue* queue, uint64_t epoch, uint64_t sequence,
    const AudioCueCommand* commands, const AudioPlayerLease* prepared, unsigned count, uint64_t clock) {
    bool duplicate;
    if (const char* error = audio_cues_check_locked(queue, epoch, sequence, commands, count, clock, &duplicate)) return error;
    if (duplicate) return nullptr;
    for (unsigned i = 0; i < count; i++) if (!cue_track(queue, commands[i].identity) ||
        (commands[i].op == AUDIO_CUE_PLAY && !prepared[i].player)) return "audio cues: missing prepared reader";
    for (unsigned i = 0; i < count; i++) {
        auto* entry = queue->entries + queue->available[--queue->free_count];
        entry->used = true; entry->prepared = prepared[i]; entry->row.command = commands[i];
        entry->track = cue_track(queue, commands[i].identity); entry->track->pending++;
        if (commands[i].scene) queue->scene_count++;
        entry->row.id = queue->next_id++; entry->row.epoch = epoch;
        cue_deadline(queue, commands[i], &entry->row.requested, &entry->row.held);
        queue->last[i] = commands[i]; queue->receipt[i] = entry->row.id;
        if (cue_past(queue, commands[i], entry->row.requested, entry->row.held, clock)) {
            if (commands[i].late == AUDIO_CUE_DROP) cue_finish(queue, entry, AUDIO_CUE_LATE, clock);
            else entry->row.requested = clock;
        }
        if (entry->used && entry->row.status == AUDIO_CUE_PENDING && !entry->row.held)
            heap_repair(queue, queue->heap_count++, entry);
    }
    queue->last_count = count; queue->sequence = sequence; audio_submix_refresh_work_locked(queue->submix); return nullptr;
}
void audio_cues_clock_locked(AudioCueQueue* queue, uint64_t clock, double seconds, double scale, bool paused) {
    bool pending = queue->scene_count != 0;
    bool changed = !queue->anchored || !pending || queue->paused != paused || queue->scale != scale ||
        (paused && queue->anchor_scene != seconds);
    if (!changed) return;
    queue->anchored = true; queue->anchor_frame = clock; queue->anchor_scene = seconds; queue->scale = scale; queue->paused = paused;
    if (!pending) return;
    for (auto& entry : queue->entries) if (entry.used && entry.row.status == AUDIO_CUE_PENDING && entry.row.command.scene) {
        heap_remove(queue, &entry);
        if (!cue_deadline(queue, entry.row.command, &entry.row.requested, &entry.row.held)) cue_finish(queue, &entry, AUDIO_CUE_INVALID, clock);
        else if (!entry.row.held) heap_repair(queue, queue->heap_count++, &entry);
    }
    audio_submix_refresh_work_locked(queue->submix);
}
void audio_cues_reset_locked(AudioCueQueue* queue, uint64_t epoch, uint64_t clock) {
    for (auto& entry : queue->entries) if (entry.used && entry.row.status == AUDIO_CUE_PENDING) cue_finish(queue, &entry, AUDIO_CUE_CANCELLED, clock);
    queue->epoch = epoch; queue->sequence = 0; queue->last_count = 0; queue->anchored = false;
    audio_submix_refresh_work_locked(queue->submix);
}
bool audio_cues_cancel_locked(AudioCueQueue* queue, uint64_t event, uint64_t clock) {
    bool found = !event;
    for (auto& entry : queue->entries) if (entry.used && entry.row.status == AUDIO_CUE_PENDING && (!event || entry.row.id == event)) {
        cue_finish(queue, &entry, AUDIO_CUE_CANCELLED, clock); found = true;
    }
    audio_submix_refresh_work_locked(queue->submix); return found;
}
unsigned audio_cues_collect_locked(AudioCueQueue* queue, uint64_t* tokens, unsigned capacity) {
    unsigned count = 0;
    if (!queue->retiring) return 0;
    for (auto& entry : queue->entries) if (entry.used && entry.row.status != AUDIO_CUE_PENDING) {
        if (count == capacity) break;
        tokens[count++] = entry.prepared.token;
        queue->retiring--; cue_release(queue, &entry);
    }
    return count;
}
AudioCueSnapshot::AudioCueSnapshot() : AudioCueSummary{},
    pending((AudioCueRow*)mem_alloc(AUDIO_CUE_LIVE_LIMIT * sizeof(AudioCueRow), MEM_CAT_RENDER)) {}
AudioCueSnapshot::~AudioCueSnapshot() { mem_free(pending); }
void audio_cues_summary_locked(AudioCueQueue* queue, AudioCueSummary* snapshot) {
    snapshot->epoch = queue->epoch; snapshot->sequence = queue->sequence;
    snapshot->next_id = queue->next_id; snapshot->history_dropped = queue->history_dropped;
    snapshot->history_count = queue->history_count; snapshot->receipt_count = queue->last_count;
    snapshot->pending_count = 0; snapshot->scene_work = queue->scene_count != 0;
    for (unsigned i = 0; i < queue->history_count; i++) snapshot->history[i] = queue->history[(queue->history_start + i) % AUDIO_CUE_HISTORY];
    memcpy(snapshot->receipt, queue->receipt, queue->last_count * sizeof(*queue->receipt));
}
void audio_cues_snapshot_locked(AudioCueQueue* queue, AudioCueSnapshot* snapshot) {
    audio_cues_summary_locked(queue, snapshot);
    if (!snapshot->pending || (!queue->heap_count && !queue->scene_count)) return;
    for (const auto& entry : queue->entries) if (entry.used && entry.row.status == AUDIO_CUE_PENDING)
        snapshot->pending[snapshot->pending_count++] = entry.row;
}
