#include "host_session.hpp"
#include "route.hpp"
#include "sha256.hpp"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>

namespace retro::runner {

HostSession::HostSession(const LoadedCore& core, Sink& sink) : core_(core), sink_(sink) {
    host_.struct_size = sizeof(rcore_host_api);
    host_.abi_major = RCORE_ABI_MAJOR;
    host_.abi_minor = RCORE_ABI_MINOR;
    host_.host_ctx = this;
    host_.log = h_log;
    host_.report = h_report;
    host_.video_submit = h_video;
    host_.video_requested = h_video_requested;
    host_.audio_push = h_audio;
    host_.set_audio_rate = h_rate;
    host_.input_get = h_input;
    host_.rumble = h_rumble;
    host_.option_get = h_option;
    host_.options_changed = h_options_changed;
    host_.save_memory = h_save;
    host_.frame_boundary = nullptr; // RUN_FRAME cores only, for now
    host_.gl_get_proc_address = nullptr; // set per session by lend_gl()
    host_.wall_clock_us = h_wall_clock;
    host_.set_frame_rate = h_frame_rate;
    host_.accessory_poll = h_accessory_poll;
    host_.accessory_notify = h_accessory_notify;
    host_.presentation_size = h_presentation_size;
}

void HostSession::offer_gpu_frames() {
    if (gpu_offered_) return;
    gpu_offered_ = true;
    gpu_caps_ = {};
    gpu_caps_.struct_size = sizeof gpu_caps_;
    if (!sink_.gpu_capabilities(gpu_caps_) || gpu_caps_.struct_size < sizeof gpu_caps_ ||
        !gpu_caps_.handle_types ||
        !gpu_caps_.sync_types || !gpu_caps_.max_images ||
        gpu_caps_.max_images > RCORE_GPU_MAX_IMAGES || !gpu_caps_.max_width ||
        !gpu_caps_.max_height) return;
    host_.gpu_frames_capabilities = h_gpu_caps;
    host_.gpu_frames_register = h_gpu_register;
    host_.gpu_frames_released = h_gpu_released;
    host_.video_submit_gpu = h_gpu_frame;
    host_.gpu_frames_unregister = h_gpu_unregister;
}

void HostSession::offer_cpu_frames() {
    host_.video_acquire_cpu = h_video_acquire_cpu;
}

std::uint32_t HostSession::h_video_acquire_cpu(void* ctx, std::uint32_t width,
                                             std::uint32_t height, std::uint32_t format,
                                             rcore_cpu_video_target* out) {
    if (!out || out->struct_size < offsetof(rcore_cpu_video_target, flags) || !width || !height ||
        (format != RCORE_PIXEL_RGBA8 && format != RCORE_PIXEL_RGBA8_X2) ||
        (format == RCORE_PIXEL_RGBA8_X2 && width > UINT32_MAX / 2) || width > UINT32_MAX / 4 ||
        std::size_t(height) > SIZE_MAX / (std::size_t(width) * 4)) return 0;
    auto* s = self(ctx);
    const bool observes_av = s->route_ && s->route_->observes_av();
    // Replay observers retain the canonical full-width byte oracle.
    if (format == RCORE_PIXEL_RGBA8_X2 && observes_av) return 0;
    // Route observers request pictures even when the host does not display.
    if (!s->video_requested_ && !observes_av) return 0;
    // The producer always gets our full local object; an older core lends
    // only the rev13 prefix. Never write our appended flags into its stack.
    const auto supplied = std::min<std::size_t>(out->struct_size, sizeof *out);
    rcore_cpu_video_target target{};
    target.struct_size = static_cast<std::uint32_t>(supplied);
    if (!s->sink_.acquire_cpu(width, height, format, target)) return 0;
    target.struct_size = static_cast<std::uint32_t>(supplied);
    std::memcpy(out, &target, supplied);
    return 1;
}

std::uint32_t HostSession::h_gpu_caps(void* ctx, rcore_gpu_capabilities* out) {
    if (!out || out->struct_size < sizeof *out) return 0;
    *out = self(ctx)->gpu_caps_;
    return 1;
}

std::uint32_t HostSession::h_gpu_register(void* ctx, const rcore_gpu_ring* ring) {
    auto* s = self(ctx);
    if (!ring || ring->struct_size < sizeof *ring || !ring->generation ||
        ring->handle_type != RCORE_GPU_HANDLE_WIN32_NT ||
        ring->sync_type != RCORE_GPU_SYNC_BINARY ||
        ring->pixel_format != RCORE_GPU_FORMAT_RGBA8 ||
        ring->flags != RCORE_GPU_ORIGIN_TOP_LEFT ||
        !(s->gpu_caps_.handle_types & ring->handle_type) ||
        !(s->gpu_caps_.sync_types & ring->sync_type) ||
        !ring->width || !ring->height || ring->width > s->gpu_caps_.max_width ||
        ring->height > s->gpu_caps_.max_height || !ring->image_count ||
        ring->image_count > s->gpu_caps_.max_images ||
        std::memcmp(ring->device_luid, s->gpu_caps_.device_luid, 8) ||
        std::memcmp(ring->device_uuid, s->gpu_caps_.device_uuid, 16) ||
        ring->device_node_mask != s->gpu_caps_.device_node_mask) return 0;
    const std::uint64_t pixels = std::uint64_t(ring->width) * ring->height;
    if (pixels > UINT64_MAX / 4) return 0;
    for (std::uint32_t i = 0; i < ring->image_count; ++i) {
        const auto& image = ring->images[i];
        if (image.struct_size < sizeof image || !image.memory_handle ||
            !image.ready_semaphore || !image.release_semaphore ||
            image.ready_semaphore == image.release_semaphore ||
            image.allocation_size < pixels * 4) return 0;
        for (std::uint32_t j = 0; j < i; ++j) {
            const auto& prior = ring->images[j];
            if (image.memory_handle == prior.memory_handle ||
                image.ready_semaphore == prior.ready_semaphore ||
                image.ready_semaphore == prior.release_semaphore ||
                image.release_semaphore == prior.ready_semaphore ||
                image.release_semaphore == prior.release_semaphore) return 0;
        }
    }
    return s->sink_.gpu_register(*ring) ? 1u : 0u;
}

std::uint32_t HostSession::h_gpu_released(void* ctx, std::uint64_t generation,
                                       std::uint32_t* released) {
    if (!released) return RCORE_GPU_RING_REFUSED;
    *released = 0;
    if (!generation) return RCORE_GPU_RING_REFUSED;
    return self(ctx)->sink_.gpu_released(generation, *released);
}

std::uint32_t HostSession::h_gpu_frame(void* ctx, const rcore_gpu_frame* frame) {
    if (!frame || frame->struct_size < sizeof *frame || !frame->generation ||
        frame->image_index >= RCORE_GPU_MAX_IMAGES) return 0;
    self(ctx)->sink_.video_progress(frame->frame_number, frame->game_frame);
    // Legacy cores may ignore demand. Complete the existing GPU ownership
    // protocol if they publish: a ready binary semaphore cannot be discarded
    // and reused as though a consumer had waited for it.
    if (self(ctx)->route_) self(ctx)->route_->gpu_video();
    return self(ctx)->sink_.gpu_frame(*frame) ? 1u : 0u;
}

void HostSession::h_gpu_unregister(void* ctx, std::uint64_t generation) {
    if (generation) self(ctx)->sink_.gpu_unregister(generation);
}

std::uint32_t HostSession::h_presentation_size(void* ctx, std::uint32_t* width, std::uint32_t* height) {
    const auto* s = self(ctx);
    if (width) *width = s->presentation_width_;
    if (height) *height = s->presentation_height_;
    return s->presentation_width_ && s->presentation_height_ ? 1u : 0u;
}

void HostSession::bind_data_accessory(std::uint32_t seat, std::uint32_t slot) {
    if (accessory_queue(seat, slot)) return;
    AccessoryQueue q;
    q.seat = seat;
    q.slot = slot;
    accessories_.push_back(std::move(q));
}

HostSession::AccessoryQueue* HostSession::accessory_queue(std::uint32_t seat, std::uint32_t slot) {
    for (AccessoryQueue& q : accessories_) {
        if (q.seat == seat && q.slot == slot) return &q;
    }
    return nullptr;
}

bool HostSession::is_data_accessory(std::uint32_t seat, std::uint32_t slot) const {
    for (const AccessoryQueue& q : accessories_) {
        if (q.seat == seat && q.slot == slot) return true;
    }
    return false;
}

bool HostSession::queue_accessory_data(std::uint32_t seat, std::uint32_t slot, const void* data,
                                       std::size_t len) {
    AccessoryQueue* q = accessory_queue(seat, slot);
    if (!q) return false;
    // An empty message would read as "nothing queued" to the core and never
    // be taken; no accessory format has one. Dropped, not queued.
    if (!len) return true;
    const auto* p = static_cast<const std::uint8_t*>(data);
    q->pending.emplace_back(p, p + len);
    return true;
}

void HostSession::begin_frame_accessories() {
    for (AccessoryQueue& q : accessories_) {
        q.frame.swap(q.pending);
        q.pending.clear();
        q.cursor = 0;
    }
}

void HostSession::set_netplay_seat(std::uint32_t slot) {
    const auto it = options_.find("netplay.local_seat");
    if (it != options_.end()) it->second = std::to_string(slot + 1);
}

bool HostSession::set_options(const std::map<std::string, std::string>& overrides,
                              std::string* error) {
    options_.clear();
    std::uint32_t n = 0;
    const rcore_option* decl = core_.api->options ? core_.api->options(&n) : nullptr;
    for (std::uint32_t i = 0; i < n; ++i) {
        const rcore_option& o = decl[i];
        options_[o.key] = o.default_value ? std::optional<std::string>(o.default_value)
                                          : std::nullopt;
    }
    for (const auto& [k, v] : overrides) {
        auto it = options_.find(k);
        if (it == options_.end()) {
            if (error) *error = "option '" + k + "': the core declares no such option";
            return false;
        }
        it->second = v;
    }
    return true;
}

void HostSession::adopt_save_regions(const rcore_save_region* regions, std::uint32_t count,
                                     const std::map<std::string, fs::path>& files) {
    regions_.clear();
    for (std::uint32_t i = 0; i < count; ++i) {
        const rcore_save_region& r = regions[i];
        SaveRegion s;
        s.id = r.id;
        s.kind = r.kind;
        s.seat = r.seat;
        s.slot = r.slot;
        // A region never saved is filled with its erase value (rev 3); the
        // core never learns whether it is fresh.
        s.erase_value = RCORE_HAS(&r, rcore_save_region, erase_value) ? r.erase_value : 0;
        s.owned.assign(static_cast<size_t>(r.size), std::uint8_t(s.erase_value));
        s.data = s.owned.data();
        s.size = s.owned.size();
        if (auto f = files.find(s.id); f != files.end()) {
            s.file = f->second;
            std::ifstream in(f->second, std::ios::binary);
            if (in) {
                in.read(reinterpret_cast<char*>(s.data), static_cast<std::streamsize>(s.size));
            }
        }
        regions_.push_back(std::move(s));
    }
}

void HostSession::adopt_external_save_regions(const rcore_save_region* regions,
                                              std::uint32_t count,
                                              const std::vector<std::uint8_t*>& memory) {
    regions_.clear();
    for (std::uint32_t i = 0; i < count && i < memory.size(); ++i) {
        const rcore_save_region& r = regions[i];
        SaveRegion s;
        s.id = r.id;
        s.kind = r.kind;
        s.seat = r.seat;
        s.slot = r.slot;
        s.erase_value = RCORE_HAS(&r, rcore_save_region, erase_value) ? r.erase_value : 0;
        s.data = memory[i];
        s.size = static_cast<size_t>(r.size);
        regions_.push_back(std::move(s));
    }
}

void HostSession::append_cartridge_save_identity(std::vector<std::string>& content) const {
    for (const SaveRegion& r : regions_) {
        if (r.kind != RCORE_SAVE_BATTERY && r.kind != RCORE_SAVE_EEPROM) continue;
        content.push_back("cartridge-save " + r.id + " " + sha256_hex(r.data, r.size));
    }
}

const SaveRegion* HostSession::cartridge_eeprom() const {
    for (const SaveRegion& r : regions_) {
        if (r.kind == RCORE_SAVE_EEPROM && r.id == "eeprom") return &r;
    }
    return nullptr;
}

void HostSession::persist_save_regions() const {
    for (const SaveRegion& r : regions_) {
        if (!r.file) continue;
        std::ofstream out(*r.file, std::ios::binary | std::ios::trunc);
        out.write(reinterpret_cast<const char*>(r.data), static_cast<std::streamsize>(r.size));
    }
}

void HostSession::h_log(void* ctx, std::uint32_t level, const char* msg) {
    self(ctx)->sink_.log(level, msg ? msg : "");
}

void HostSession::h_report(void* ctx, const rcore_event* e) {
    if (e) self(ctx)->sink_.event(*e);
}

void HostSession::h_video(void* ctx, const rcore_frame* f) {
    auto* s = self(ctx);
    const bool observes_av = s->route_ && s->route_->observes_av();
    if (f && observes_av) s->route_->video(*f);
    if (f) {
        s->sink_.video_progress(f->frame_number,
            f->struct_size >= offsetof(rcore_frame, game_frame) + sizeof f->game_frame ? f->game_frame : 0);
        if (s->video_requested_ || observes_av) s->sink_.frame(*f);
    }
}

std::uint32_t HostSession::h_video_requested(void* ctx, std::uint64_t frame, std::uint64_t picture) {
    auto* s = self(ctx);
    s->sink_.video_progress(frame, picture);
    // Routes/recordings observe per-field pictures; never suppress those.
    return s->video_requested_ || (s->route_ && s->route_->observes_av());
}

void HostSession::h_audio(void* ctx, const std::int16_t* s, std::uint32_t n) {
    auto* host = self(ctx);
    if (host->route_ && host->route_->observes_av()) host->route_->audio(s, n);
    host->sink_.audio(s, n);
}

void HostSession::h_rate(void* ctx, std::uint32_t hz) { self(ctx)->sink_.audio_rate(hz); }

void HostSession::h_input(void* ctx, std::uint32_t seat, rcore_pad* out) {
    if (!out) return;
    rcore_pad pad{};
    pad.struct_size = sizeof(rcore_pad);
    HostSession* s = self(ctx);
    if (s->route_ && s->route_->input(seat, pad)) { *out = pad; return; }
    // A seat bound to a data accessory reads no pad (rev 7): the console sees
    // the accessory alone on that port. Decided here, on the one path every
    // mode shares, so neither a Sink nor a hub can leak a pad into it.
    bool accessory_seat = false;
    for (const AccessoryQueue& q : s->accessories_) accessory_seat |= q.seat == seat && q.slot == 0;
    if (seat < RCORE_MAX_SEATS && !accessory_seat) {
        if (s->input_source_) s->input_source_(seat, pad);
        else s->sink_.input(seat, pad);
    }
    if (s->route_) s->route_->delivered(seat,pad);
    *out = pad;
}

void HostSession::h_rumble(void* ctx, std::uint32_t seat, std::uint16_t lo, std::uint16_t hi) {
    self(ctx)->sink_.rumble(seat, lo, hi);
}

const char* HostSession::h_option(void* ctx, const char* key) {
    HostSession* s = self(ctx);
    auto it = s->options_.find(key ? key : "");
    if (it == s->options_.end()) {
        // Rev 3: an undeclared key is a contract violation, and NULL must only
        // ever mean "unset" -- so the session ends here, naming the key.
        std::fprintf(stderr,
                     "retro-core-runner: FAULT: option_get(\"%s\"): the core asked for a key "
                     "it did not declare\n",
                     key ? key : "(null)");
        std::fflush(stderr);
        std::exit(3);
    }
    return it->second ? it->second->c_str() : nullptr;
}

std::uint32_t HostSession::h_options_changed(void*) { return 0; }

void* HostSession::h_save(void* ctx, const char* id) {
    for (SaveRegion& r : self(ctx)->regions_) {
        if (id && r.id == id) return r.data;
    }
    return nullptr;
}

void* HostSession::h_gl_proc(void* ctx, const char* name) {
    HostSession* s = self(ctx);
    return s->gl_proc_ ? s->gl_proc_(name) : nullptr;
}

void HostSession::h_frame_rate(void* ctx, std::uint32_t num, std::uint32_t den) {
    // num or den of 0 withdraws a stated rate; pass both through as 0.
    if (!num || !den) num = den = 0;
    self(ctx)->sink_.frame_rate(num, den);
}

std::size_t HostSession::h_accessory_poll(void* ctx, std::uint32_t seat, std::uint32_t slot,
                                          void* buf, std::size_t cap) {
    AccessoryQueue* q = self(ctx)->accessory_queue(seat, slot);
    if (!q) return 0;
    if (q->cursor >= q->frame.size()) {
        // The drain is complete. Rewind, so a second drain in this frame --
        // a resimulation, say -- sees the same sequence (the frame's bytes
        // are stable until begin_frame_accessories()).
        q->cursor = 0;
        return 0;
    }
    const std::vector<std::uint8_t>& m = q->frame[q->cursor];
    if (!buf || cap < m.size()) return m.size(); // too small: the size needed, nothing taken
    std::memcpy(buf, m.data(), m.size());
    ++q->cursor;
    return m.size();
}

void HostSession::h_accessory_notify(void* ctx, std::uint32_t seat, std::uint32_t slot,
                                     const void* data, std::size_t len) {
    if (!data && len) return;
    self(ctx)->sink_.accessory_notify(seat, slot, data, len);
}

std::uint64_t HostSession::h_wall_clock(void* ctx) {
    // Netplay: the agreed epoch plus the frames run at a nominal 60 Hz -- a
    // pure function of the frame number (rev 4). Not the core's stated rate:
    // a core states it only on live frames, so it is not a function of the
    // frame number once a replay has run.
    HostSession* s = self(ctx);
    if (s->clock_tick_) return s->clock_epoch_us_ + s->clock_tick_() * 1000000ull / 60ull;
    // Offline: real time.
    using namespace std::chrono;
    const auto live = static_cast<std::uint64_t>(
        duration_cast<microseconds>(system_clock::now().time_since_epoch()).count());
    return s->route_ ? s->route_->clock(live) : live;
}

} // namespace retro::runner
