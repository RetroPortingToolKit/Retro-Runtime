// retro-core-runner -- the child process that runs an rcore core for the
// Retro frontend (docs/HOST_LIFECYCLE.md, docs/CORE_ABI.md).
//
// This first cut is the HEADLESS mode: load a core, check its sidecar
// manifest against the library's own info, run N frames, and write what the
// n64lle parity gate compares. Its command line and outputs match n64lle's
// rcore_probe, so tools/rust_parity/core_parity.sh grades this runner with
// RCORE_PROBE=<this binary> and no other change. A runner that matches the
// goldens the SDL harness matches is the same machine. The hub link (shared
// memory, docs/HOST_LIFECYCLE.md §4) is the next mode; HostSession is shared.
//
// Outputs in --out:
//   state_hash.tsv  written by the core itself into cache_dir
//                   (option developer.state_hash_every)
//   shot.ppm        the last submitted frame (P6, RGB)
//   summary.txt     the RUN_DONE / RDRAM_HASH / DISPATCH_STATS lines the core
//                   logged
//   events.tsv      every report(): BRIDGE / DISPATCH_MISS / FAULT
//   core.log        every log() line
//
// --version prints what this binary is, one "key value" per line: the release
// version and commit compiled in, the link protocol and rcore ABI it speaks,
// whether --gl is available, whether it takes --package (game_package), and
// whether it answers --describe (describe). Release packaging and hosts read
// it back.
//
// --describe --core <library> [--package <library>]: what the core DECLARES,
// for a host building a settings page -- no ROM, no init, no session. The
// library is loaded and its sidecar checked as for a run, then options() and
// input_descriptors() are read (both "before load", rcore.h) and printed as
// TAB-separated records, one per line (docs/CORE_RUNNER.md, "--describe"):
//   describe 1
//   core     <core_id> <core_version> <platforms>
//   option   <key> <type> <flags> <has_default> <default> <int_min> <int_max>
//            <label> <description>
//   value    <key> <one enum value>        (after its option, in declared order)
//   input    <button> <axis> <axis_direction> <label>
//   accessory <id> <label> <flags> <seat_mask> <slot_mask>
// Nothing else goes to stdout. A refusal is exit 2, as for a run.
//
// --vruN (N = 1-4): the VRU microphone on seat N, the n64.vru data accessory
// (rcore rev 7, docs/CORE_ABI.md "Accessory data"), slot 0, no content. The
// core must declare accessory_data and the type, or the runner exits 2. That
// seat reads no pad. Headless, --accessory-script <file> feeds the accessory:
// one `frame<TAB>seat<TAB>slot<TAB>bytes` line per message, seen by the core
// in that frame; what the core notifies back prints to stderr as
//   ACCESSORY_NOTIFY <seat> <slot> <bytes>
// --data-accessory <type>:<seat>:<slot> binds any content-free accessory
// declared by the core. Seats and slots are zero-based; pads remain available
// when the data channel occupies a slot other than the controller's slot 0.
//
// --package <library>: a GAME_PACKAGE core's generated-code package, passed
// as rcore_load_params.package_path. Required for such a core, refused for
// any other. The runner hashes it (SHA-256) and prints it beside the core's.
//
// Exit codes: 0 ok; 1 a frame failed or the core reported a FAULT; 2 a
// refusal before the core ran (bad arguments, load, ABI, manifest); 3 the
// core broke the contract (an undeclared option key).

#include "core_library.hpp"
#include "core_manifest.hpp"
#include "host_session.hpp"
#include "net_module.hpp"
#include "net_session.hpp"
#include "link_protocol.hpp"
#include "runner_link.hpp"
#include "runtime_version.h"
#include "sha256.hpp"
#include "state_keeper.hpp"
#include "transport.hpp"
#include "route.hpp"

#include <array>
#include <algorithm>
#include <chrono>
#include <cinttypes>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iterator>
#include <map>
#include <thread>
#include <optional>
#include <string>
#include <utility>
#include <vector>
#include <csignal>

#if defined(RETRO_RUNNER_HAVE_SDL3)
#  include <SDL3/SDL.h>
#endif
#if defined(_WIN32)
#  include <fcntl.h>
#  include <io.h>
#endif

using namespace retro::runner;

namespace {
volatile std::sig_atomic_t route_stop = 0;
void request_route_stop(int) { route_stop = 1; }

[[noreturn]] void die(const std::string& msg) {
    std::fprintf(stderr, "retro-core-runner: %s\n", msg.c_str());
    std::exit(2);
}

// Script-only bits above every RCORE_PAD_* button: a direction of the right
// stick at full deflection (+y is up), which is where a core with a second
// cluster reads it -- n64lle's C buttons are RCORE_AXIS_RX/RY (rcore.h rev 6).
constexpr std::uint32_t kScriptCLeft = 1u << 28, kScriptCRight = 1u << 29, kScriptCUp = 1u << 30,
                        kScriptCDown = 1u << 31;
constexpr std::uint32_t kScriptStick = kScriptCLeft | kScriptCRight | kScriptCUp | kScriptCDown;
// Scripted directions drive the left analog stick; C directions drive the right.
constexpr std::uint32_t kScriptLeft = 1u << 20, kScriptRight = 1u << 21,
                        kScriptUp = 1u << 22, kScriptDown = 1u << 23;
constexpr std::uint32_t kScriptLeftStick = kScriptLeft | kScriptRight | kScriptUp | kScriptDown;

std::uint32_t script_buttons(const std::string& s) {
    std::uint32_t b = 0;
    size_t start = 0;
    while (start <= s.size()) {
        const size_t plus = s.find('+', start);
        const std::string tok = s.substr(start, plus == std::string::npos ? std::string::npos
                                                                          : plus - start);
        if (tok.empty() || tok == "-" || tok == "none") {
        } else if (tok == "a") b |= RCORE_PAD_SOUTH;
        else if (tok == "b") b |= RCORE_PAD_WEST;
        else if (tok == "z") b |= RCORE_PAD_L2;
        else if (tok == "l") b |= RCORE_PAD_L1;
        else if (tok == "r") b |= RCORE_PAD_R1;
        else if (tok == "start") b |= RCORE_PAD_START;
        else if (tok == "dup") b |= RCORE_PAD_DPAD_UP;
        else if (tok == "ddown") b |= RCORE_PAD_DPAD_DOWN;
        else if (tok == "dleft") b |= RCORE_PAD_DPAD_LEFT;
        else if (tok == "dright") b |= RCORE_PAD_DPAD_RIGHT;
        else if (tok == "left") b |= kScriptLeft;
        else if (tok == "right") b |= kScriptRight;
        else if (tok == "up") b |= kScriptUp;
        else if (tok == "down") b |= kScriptDown;
        else if (tok == "cleft") b |= kScriptCLeft;
        else if (tok == "cright") b |= kScriptCRight;
        else if (tok == "cup") b |= kScriptCUp;
        else if (tok == "cdown") b |= kScriptCDown;
        else die("--input-script: unknown button '" + tok + "'");
        if (plus == std::string::npos) break;
        start = plus + 1;
    }
    return b;
}

// Headless: everything to files, input from a script on seat 0.
class HeadlessSink final : public Sink {
public:
    HeadlessSink(const fs::path& out, bool seat0,
                 std::vector<std::pair<std::uint64_t, std::uint32_t>> script,
                 const std::uint64_t* frame)
        : seat0_(seat0), script_(std::move(script)), frame_(frame),
          log_(out / "core.log"), events_(out / "events.tsv") {}

    void log(std::uint32_t level, const char* msg) override {
        log_ << level << '\t' << msg << '\n';
        if (!std::strncmp(msg, "RUN_DONE ", 9) || !std::strncmp(msg, "RDRAM_HASH ", 11) ||
            !std::strncmp(msg, "DISPATCH_STATS ", 15)) {
            summary.emplace_back(msg);
        }
        if (level <= RCORE_LOG_WARN) std::fprintf(stderr, "core[%u]: %s\n", level, msg);
    }

    void event(const rcore_event& e) override {
        const char* kind = e.kind == RCORE_EVENT_DISPATCH_MISS ? "DISPATCH_MISS"
                           : e.kind == RCORE_EVENT_BRIDGE      ? "BRIDGE"
                           : e.kind == RCORE_EVENT_FAULT       ? "FAULT"
                                                               : "?";
        const char* d = e.detail ? e.detail : "";
        if (e.kind == RCORE_EVENT_FAULT) {
            ++faults;
            std::fprintf(stderr, "core FAULT: %s\n", d);
        }
        if (e.kind == RCORE_EVENT_BRIDGE) ++bridges;
        char addr[24]; // "0x" + 16 hex digits: guest addresses arrive sign-extended
        std::snprintf(addr, sizeof addr, "0x%08llx",
                      static_cast<unsigned long long>(e.guest_address));
        events_ << kind << '\t' << e.frame_number << '\t' << addr << '\t' << d << '\n';
    }

    void frame(const rcore_frame& f) override {
        if (f.pixel_format != RCORE_PIXEL_RGBA8) die("the core submitted a pixel format this runner does not know");
        const auto* rows = static_cast<const std::uint8_t*>(f.pixels);
        last.clear();
        for (std::uint32_t y = 0; y < f.height; ++y) {
            last.insert(last.end(), rows + size_t(y) * f.stride,
                        rows + size_t(y) * f.stride + size_t(f.width) * 4);
        }
        last_w = f.width;
        last_h = f.height;
        ++frames_seen;
    }

    void audio(const std::int16_t*, std::uint32_t n) override { audio_frames += n; }
    void audio_rate(std::uint32_t hz) override { audio_hz = hz; }
    void frame_rate(std::uint32_t num, std::uint32_t den) override {
        if (num == rate_num && den == rate_den) return;
        rate_num = num;
        rate_den = den;
        if (num) {
            std::printf("frame rate: %u/%u (%.4f Hz)\n", num, den, double(num) / den);
        } else {
            std::printf("frame rate: withdrawn\n");
        }
    }

    void input(std::uint32_t seat, rcore_pad& pad) override {
        if (seat != 0 || !seat0_) return; // other seats: no controller
        // A controller in port 1 that nobody touches unless the script says.
        pad.connected = 1;
        std::uint32_t held = 0;
        for (const auto& [at, buttons] : script_) {
            if (at <= *frame_) held = buttons;
        }
        pad.buttons = held & ~(kScriptStick | kScriptLeftStick);
        pad.axes[RCORE_AXIS_LX] = (held & kScriptLeft) ? -32767 : (held & kScriptRight) ? 32767 : 0;
        pad.axes[RCORE_AXIS_LY] = (held & kScriptUp) ? 32767 : (held & kScriptDown) ? -32767 : 0;
        pad.axes[RCORE_AXIS_RX] = (held & kScriptCLeft) ? -32767 : (held & kScriptCRight) ? 32767 : 0;
        pad.axes[RCORE_AXIS_RY] = (held & kScriptCUp) ? 32767 : (held & kScriptCDown) ? -32767 : 0;
    }

    // With no hub to hand them to, an accessory's messages go to stderr, one
    // line each, where a test reads them beside the FAULT lines.
    void accessory_notify(std::uint32_t seat, std::uint32_t slot, const void* data,
                          std::size_t len) override {
        std::fprintf(stderr, "ACCESSORY_NOTIFY %u %u %.*s\n", seat, slot, static_cast<int>(len),
                     static_cast<const char*>(data));
    }

    std::vector<std::string> summary;
    std::vector<std::uint8_t> last;
    std::uint32_t last_w = 0, last_h = 0;
    std::uint64_t frames_seen = 0, audio_frames = 0;
    std::uint32_t audio_hz = 0, faults = 0, bridges = 0;
    std::uint32_t rate_num = 0, rate_den = 0;

private:
    bool seat0_;
    std::vector<std::pair<std::uint64_t, std::uint32_t>> script_;
    const std::uint64_t* frame_;
    std::ofstream log_, events_;
};

void write_ppm(const fs::path& path, const std::vector<std::uint8_t>& rgba, std::uint32_t w,
               std::uint32_t h) {
    std::ofstream f(path, std::ios::binary);
    if (!f) die(path.string() + ": cannot write");
    f << "P6\n" << w << ' ' << h << "\n255\n";
    for (size_t i = 0; i + 4 <= rgba.size(); i += 4) {
        f.write(reinterpret_cast<const char*>(&rgba[i]), 3);
    }
}

#if defined(RETRO_RUNNER_HAVE_SDL3)
void* sdl_gl_proc(const char* name) {
    return reinterpret_cast<void*>(SDL_GL_GetProcAddress(name));
}

// A hidden window's GL context, current on this thread for every core call --
// but only a 4.3+ one (docs/CORE_ABI.md, ruling 1: GL_COMPUTE needs compute
// shaders). Below that, nothing is lent, and a GL_COMPUTE core runs its
// software path and says so. macOS OpenGL stops at 4.1, so a Mac never lends.
void lend_gl_context(HostSession& session) {
    if (!SDL_Init(SDL_INIT_VIDEO)) die(std::string("SDL_Init: ") + SDL_GetError());
#if defined(__APPLE__)
    // The newest context macOS has, so the version check below reports it.
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_MAJOR_VERSION, 4);
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_MINOR_VERSION, 1);
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_PROFILE_MASK, SDL_GL_CONTEXT_PROFILE_CORE);
#endif
    SDL_Window* win =
        SDL_CreateWindow("retro-core-runner", 64, 64, SDL_WINDOW_OPENGL | SDL_WINDOW_HIDDEN);
    if (!win) die(std::string("SDL_CreateWindow: ") + SDL_GetError());
    SDL_GLContext ctx = SDL_GL_CreateContext(win);
    if (!ctx || !SDL_GL_MakeCurrent(win, ctx)) die(std::string("GL context: ") + SDL_GetError());
    // GL_MAJOR_VERSION / GL_MINOR_VERSION exist from 3.0; an older context
    // leaves them untouched, so 0.0 reads as "too old".
    using get_int_fn = void (*)(unsigned, int*);
    auto get_int = reinterpret_cast<get_int_fn>(SDL_GL_GetProcAddress("glGetIntegerv"));
    int major = 0, minor = 0;
    if (get_int) {
        get_int(0x821B, &major);
        get_int(0x821C, &minor);
    }
    if (major < 4 || (major == 4 && minor < 3)) {
        SDL_GL_DestroyContext(ctx);
        SDL_DestroyWindow(win);
        std::printf("gl: the context is %d.%d, below 4.3: lending none, so a GL_COMPUTE core "
                    "runs its software path\n", major, minor);
        return;
    }
    session.lend_gl(sdl_gl_proc);
    std::printf("gl: lent a context (hidden SDL window, driver %s)\n", SDL_GetCurrentVideoDriver());
}
#endif

void print_version() {
#if defined(RETRO_RUNNER_HAVE_SDL3)
    const int gl = 1;
#else
    const int gl = 0;
#endif
    std::printf("retro-core-runner %s\n"
                "version %s\n"
                "commit %s\n"
                "link_protocol %u.%u\n"
                "rcore_abi_major %u\n"
                "rcore_draft_revision %u\n"
                "gl %d\n"
                "game_package 1\n"
                "describe 1\n"
                "resolve_mod_plan 1\n"
                "transfer_pak_seats %zu\n"
                "netplay %d\n"
                "netplay_module_abi %u\n"
                "accessory_data 1\n"
                "safe_interactive_recording 1\n"
                "boot_routes 1\n",
                RETRO_RUNTIME_VERSION, RETRO_RUNTIME_VERSION, RETRO_RUNTIME_COMMIT,
                retro::corelink::kProtocolMajor, retro::corelink::kProtocolMinor,
                RCORE_ABI_MAJOR, RCORE_DRAFT_REVISION, gl, retro::runner::kTransferPakSeats,
                NetSession::compiled_in() ? 1 : 0, retro::runner::net_module_abi_required());
}

// One --describe field: \ TAB LF CR escaped, so a record is one line; a NULL
// C string is the empty field.
std::string describe_field(const char* s) {
    std::string out;
    for (; s && *s; ++s) {
        switch (*s) {
        case '\\': out += "\\\\"; break;
        case '\t': out += "\\t"; break;
        case '\n': out += "\\n"; break;
        case '\r': out += "\\r"; break;
        default: out += *s;
        }
    }
    return out;
}

// --describe: print what the core declares, exactly as declared, and nothing
// the runner would have to make up. Neither init nor load is called.
void print_description(const LoadedCore& core) {
#if defined(_WIN32)
    _setmode(_fileno(stdout), _O_BINARY); // records end in LF on every OS
#endif
    const rcore_core_info& info = *core.info;
    std::string out = "describe\t1\n";
    out += "core\t" + describe_field(info.core_id) + '\t' + describe_field(info.core_version) +
           '\t' + describe_field(info.platforms) + '\n';
    std::uint32_t n = 0;
    const rcore_option* opts = core.api->options ? core.api->options(&n) : nullptr;
    for (std::uint32_t i = 0; opts && i < n; ++i) {
        const rcore_option& o = opts[i];
        const std::string key = describe_field(o.key);
        std::string type = o.type == RCORE_OPT_ENUM     ? "enum"
                           : o.type == RCORE_OPT_BOOL   ? "bool"
                           : o.type == RCORE_OPT_INT    ? "int"
                           : o.type == RCORE_OPT_STRING ? "string"
                                                        : std::to_string(o.type);
        std::string flags;
        if (o.flags & RCORE_OPT_FLAG_RESTART) flags += ",restart";
        if (o.flags & RCORE_OPT_FLAG_NETPLAY) flags += ",netplay";
        if (o.flags & RCORE_OPT_FLAG_DEVELOPER) flags += ",developer";
        flags = flags.empty() ? "-" : flags.substr(1);
        char range[48];
        std::snprintf(range, sizeof range, "%" PRId64 "\t%" PRId64, o.int_min, o.int_max);
        out += "option\t" + key + '\t' + type + '\t' + flags + '\t' +
               (o.default_value ? "1" : "0") + '\t' + describe_field(o.default_value) + '\t' +
               range + '\t' + describe_field(o.label) + '\t' + describe_field(o.description) +
               '\n';
        if (o.type == RCORE_OPT_ENUM && o.values) {
            for (const char* const* v = o.values; *v; ++v) {
                out += "value\t" + key + '\t' + describe_field(*v) + '\n';
            }
        }
    }
    n = 0;
    const rcore_input_descriptor* descs =
        core.api->input_descriptors ? core.api->input_descriptors(&n) : nullptr;
    for (std::uint32_t i = 0; descs && i < n; ++i) {
        const rcore_input_descriptor& d = descs[i];
        out += "input\t" + std::to_string(d.button) + '\t' + std::to_string(d.axis) + '\t' +
               std::to_string(d.axis_direction) + '\t' + describe_field(d.label) + '\n';
    }
    // Accessory types, so a host can offer a seat's pak dropdown (the Transfer
    // Pak, the VRU) without guessing what the core takes where.
    n = 0;
    const rcore_accessory_type* types =
        core.api->accessory_types ? core.api->accessory_types(&n) : nullptr;
    for (std::uint32_t i = 0; types && i < n; ++i) {
        const rcore_accessory_type& t = types[i];
        std::string flags;
        if (t.flags & RCORE_ACC_FLAG_CONTENT) flags += ",content";
        if (t.flags & RCORE_ACC_FLAG_SAVE) flags += ",save";
        if (t.flags & RCORE_ACC_FLAG_NETPLAY) flags += ",netplay";
        flags = flags.empty() ? "-" : flags.substr(1);
        char masks[24];
        std::snprintf(masks, sizeof masks, "%x\t%x", t.seat_mask, t.slot_mask);
        out += "accessory\t" + describe_field(t.id) + '\t' + describe_field(t.label) + '\t' +
               flags + '\t' + masks + '\n';
    }
    std::fwrite(out.data(), 1, out.size(), stdout);
    std::fflush(stdout);
}

} // namespace

int main(int argc, char** argv) {
    // UTF-8 on every OS: Windows' argv is the ANSI code page (transport.hpp).
    const std::vector<std::string> args = retro::corelink::utf8_args(argc, argv);
    argc = static_cast<int>(args.size());
    std::string core_path, rom, package, title_dir = ".";
    fs::path out = ".";
    std::uint64_t frames = 60;
    std::optional<fs::path> load_state;
    // --tpakN-rom / -save / -rtc, N = 1-4: seat N's Transfer Pak cartridge,
    // its battery save and its MBC3 clock.
    std::array<std::string, retro::runner::kTransferPakSeats> tpak_roms;
    std::array<std::optional<fs::path>, retro::runner::kTransferPakSeats> tpak_saves, tpak_rtcs;
    // --vruN, N = 1-4: the VRU microphone on seat N (rev 7 data accessory).
    std::array<bool, retro::runner::kVruSeats> vru_seats{};
    std::vector<retro::runner::DataAccessory> requested_accessories;
    std::optional<fs::path> accessory_script;
    std::string link_handles;
    bool gl = false, strict = false, seat0 = true, list_options = false, link = false, unpaced = false;
    bool describe = false;
    bool resolve_mod_plan = false;
    std::optional<std::uint64_t> replay_at;
    RouteArgs route_args;
    route_args.runner = retro::corelink::utf8_path(args[0]);
    if (const char* p = std::getenv("RETRO_RECORD_ROUTE")) route_args.record = retro::corelink::utf8_path(p);
    if (const char* p = std::getenv("RETRO_PLAY_ROUTE")) route_args.play = retro::corelink::utf8_path(p);
    if (const char* p = std::getenv("RETRO_ROUTE_VERDICT")) route_args.verdict = retro::corelink::utf8_path(p);
    if (const char* p = std::getenv("RETRO_ROUTE_RUNNER_REFERENCE")) route_args.runner_reference = retro::corelink::utf8_path(p);
    if (const char* p = std::getenv("RETRO_ROUTE_TAKEOVER")) route_args.takeover = std::strcmp(p,"1")==0;
    std::map<std::string, std::string> overrides;
    std::vector<std::pair<std::uint64_t, std::uint32_t>> script;
    // Netplay (net_session.hpp): any --net-* flag makes this a netplay run.
    bool netplay = false;
    NetParams net;

    for (int i = 1; i < argc; ++i) {
        const std::string a = args[i];
        auto val = [&]() -> std::string {
            if (i + 1 >= argc) die(a + " needs a value");
            return args[++i];
        };
        auto num = [&](const std::string& v) -> std::uint64_t {
            char* end = nullptr;
            const unsigned long long n = std::strtoull(v.c_str(), &end, 10);
            if (v.empty() || *end) die(a + ": not a number: " + v);
            return n;
        };
        if (a == "--version") {
            print_version();
            return 0;
        } else if (a == "--core") core_path = val();
        else if (a == "--rom") rom = val();
        else if (a == "--package") package = val();
        else if (a == "--title-dir") title_dir = val();
        else if (a == "--out") out = retro::corelink::utf8_path(val());
        else if (a == "--frames") frames = num(val());
        else if (a == "--load-state") load_state = retro::corelink::utf8_path(val());
        else if (a.size() == 11 && a.compare(0, 6, "--tpak") == 0 && a[6] >= '1' &&
                 a[6] < static_cast<char>('1' + retro::runner::kTransferPakSeats) &&
                 a.compare(7, 4, "-rom") == 0)
            tpak_roms[static_cast<std::size_t>(a[6] - '1')] = val();
        else if (a.size() == 12 && a.compare(0, 6, "--tpak") == 0 && a[6] >= '1' &&
                 a[6] < static_cast<char>('1' + retro::runner::kTransferPakSeats) &&
                 a.compare(7, 5, "-save") == 0)
            tpak_saves[static_cast<std::size_t>(a[6] - '1')] = retro::corelink::utf8_path(val());
        else if (a.size() == 11 && a.compare(0, 6, "--tpak") == 0 && a[6] >= '1' &&
                 a[6] < static_cast<char>('1' + retro::runner::kTransferPakSeats) &&
                 a.compare(7, 4, "-rtc") == 0)
            tpak_rtcs[static_cast<std::size_t>(a[6] - '1')] = retro::corelink::utf8_path(val());
        else if (a.size() == 6 && a.compare(0, 5, "--vru") == 0 && a[5] >= '1' &&
                 a[5] < static_cast<char>('1' + retro::runner::kVruSeats))
            vru_seats[static_cast<std::size_t>(a[5] - '1')] = true;
        else if (a == "--data-accessory") {
            const auto declaration = val();
            const auto first = declaration.find(':');
            const auto second = first == std::string::npos ? first : declaration.find(':', first + 1);
            if (first == 0 || first == std::string::npos || second == std::string::npos ||
                declaration.find(':', second + 1) != std::string::npos)
                die("--data-accessory requires <type>:<seat>:<slot>");
            const auto seat = num(declaration.substr(first + 1, second - first - 1));
            const auto slot = num(declaration.substr(second + 1));
            if (seat >= 32 || slot >= 32) die("--data-accessory seat and slot must be in 0..31");
            requested_accessories.push_back({static_cast<std::uint32_t>(seat),
                                            static_cast<std::uint32_t>(slot), declaration.substr(0, first)});
        }
        else if (a == "--accessory-script") accessory_script = retro::corelink::utf8_path(val());
        else if (a == "--gl") gl = true;
        else if (a == "--link") link = true;
        else if (a == "--link-handles") link_handles = val();
        else if (a == "--strict") strict = true;
        else if (a == "--unpaced") unpaced = true;
        else if (a == "--no-seats") seat0 = false;
        else if (a == "--list-options") list_options = true;
        else if (a == "--describe") describe = true;
        else if (a == "--resolve-mod-plan") resolve_mod_plan = true;
        else if (a == "--replay-at") replay_at = num(val());
        else if (a == "--record-route") route_args.record = retro::corelink::utf8_path(val());
        else if (a == "--play-route") route_args.play = retro::corelink::utf8_path(val());
        else if (a == "--route-verdict") route_args.verdict = retro::corelink::utf8_path(val());
        else if (a == "--route-runner-reference") route_args.runner_reference = retro::corelink::utf8_path(val());
        else if (a == "--route-takeover") route_args.takeover = true;
        else if (a == "--route-allow-core-change") route_args.allow_core_change = true;
        else if (a == "--route-mark") {
            const auto mark = val(); const auto sep = mark.find(':');
            if (sep == std::string::npos || sep == mark.size()-1) die("--route-mark FIELD:NAME");
            const auto at = num(mark.substr(0,sep));
            if (!at || !route_args.marks.emplace(at,mark.substr(sep+1)).second) die("duplicate or zero route mark");
        }
        else if (a == "--net-module") { netplay = true; net.module_path = val(); }
        else if (a == "--net-slot") { netplay = true; net.slot = static_cast<int>(num(val())); }
        else if (a == "--net-slots") { netplay = true; net.slots = static_cast<int>(num(val())); }
        else if (a == "--net-occupied") { netplay = true; net.occupied = static_cast<std::uint32_t>(num(val())); }
        else if (a == "--net-delay") { netplay = true; net.delay = static_cast<int>(num(val())); }
        else if (a == "--net-prediction") { netplay = true; net.prediction = static_cast<int>(num(val())); }
        else if (a == "--net-session") { netplay = true; net.session_id = static_cast<std::uint32_t>(num(val())); }
        else if (a == "--net-epoch") { netplay = true; net.epoch_s = num(val()); }
        else if (a == "--net-bind") { netplay = true; net.bind = val(); }
        else if (a == "--net-peer") { netplay = true; net.peer = val(); }
        else if (a == "--net-relay") { netplay = true; net.peer = val(); net.via_relay = true; }
        else if (a == "--net-recover-connection") { netplay = true; net.recover_connection = true; }
        else if (a == "--net-content") { netplay = true; net.content.push_back(val()); }
        else if (a == "--net-confirmed-eeprom") {
            netplay = true;
            net.confirmed_eeprom = retro::corelink::utf8_path(val());
            if (net.confirmed_eeprom.empty()) die("--net-confirmed-eeprom requires a path");
        }
        else if (a == "--opt") {
            const std::string kv = val();
            const auto eq = kv.find('=');
            if (eq == std::string::npos) die("--opt key=value");
            overrides[kv.substr(0, eq)] = kv.substr(eq + 1);
        } else if (a == "--input-script") {
            const std::string s = val();
            size_t start = 0;
            while (start <= s.size()) {
                const size_t comma = s.find(',', start);
                const std::string ev = s.substr(start, comma == std::string::npos
                                                           ? std::string::npos
                                                           : comma - start);
                const auto colon = ev.find(':');
                if (colon == std::string::npos) die("--input-script F:buttons,...");
                script.emplace_back(num(ev.substr(0, colon)), script_buttons(ev.substr(colon + 1)));
                if (comma == std::string::npos) break;
                start = comma + 1;
            }
        } else {
            die("unknown argument " + a);
        }
    }
    if (core_path.empty()) die("--core <library> is required");
    if (resolve_mod_plan && (describe || link || netplay || route_args.active() || load_state || replay_at))
        die("--resolve-mod-plan requires a standalone cold load");
    if (route_args.active() && (netplay || load_state || replay_at || accessory_script || !requested_accessories.empty() ||
        std::any_of(vru_seats.begin(),vru_seats.end(),[](bool v){return v;}) ||
        std::any_of(tpak_roms.begin(),tpak_roms.end(),[](const auto& v){return !v.empty();})))
        die("boot routes refuse netplay, loaded states and accessories");
    if (!route_args.play.empty() && (!script.empty() || !route_args.record.empty()))
        die("--play-route refuses an input script or recorder");
    if (route_args.takeover && (!link || route_args.play.empty())) die("--route-takeover requires link playback");
    if (net.module_path.empty())
        if (const char* e = std::getenv("RETRO_NETPLAY_MODULE")) net.module_path = e;
    if (netplay && (replay_at || load_state))
        die("netplay starts from a cold boot: --replay-at and --load-state are refused");
    if (netplay && !NetSession::compiled_in())
        die("--net-*: this runner was built without recomp-net (RETRO_RUNTIME_RECOMP_NET_DIR)");
    if (netplay && net.slot != 0 && net.peer.empty())
        die("--net-peer <host:port> is required for a guest (seat > 0)");
    if (rom.empty() && !describe) die("--rom <image> is required");
    std::error_code ec;
    if (!describe) fs::create_directories(out, ec);

    // ---- load: hash the file that is loaded, then the one symbol ---------
    LoadedCore core;
    std::string err;
    /* A DEVELOPER'S ENVIRONMENT FOR A SESSION (2026-10-09). A runner the
    launcher starts on Android inherits no shell, so `<out>/runner.env` --
    KEY=VALUE lines, '#' comments -- is applied before the core loads, each
    line said on stderr (runner.log). For A/B toggles (RETRO_PERF_HINT,
    RETRO_PIN_FAST) and the core's getenv() diagnostics inside a real session.
    Absent: nothing changes. */
    if (!out.empty()) {
        std::ifstream envf(out / "runner.env");
        std::string line;
        while (envf && std::getline(envf, line)) {
            while (!line.empty() && (line.back() == '\r' || line.back() == ' ')) line.pop_back();
            if (line.empty() || line[0] == '#') continue;
            const std::size_t eq = line.find('=');
            if (eq == std::string::npos || eq == 0) continue;
            const std::string key = line.substr(0, eq), val = line.substr(eq + 1);
#if defined(_WIN32)
            _putenv_s(key.c_str(), val.c_str());
#else
            setenv(key.c_str(), val.c_str(), 1);
#endif
            std::fprintf(stderr, "runner.env: %s=%s\n", key.c_str(), val.c_str());
        }
    }
    if (!load_core(retro::corelink::utf8_path(core_path), core, &err)) die(err);
    const rcore_core_info& info = *core.info;
    // --describe's stdout is its records alone: the lines a run prints about
    // the core and its sidecar are left out, the checks are not.
    if (!describe) {
        std::printf("core: %s %s platforms=%s capabilities=0x%llx state_compat_id=%s\n",
                    info.core_id, info.core_version, info.platforms,
                    static_cast<unsigned long long>(info.capabilities),
                    info.state_compat_id ? info.state_compat_id : "NULL");
        std::printf("identity: sha256 %s\n", core.sha256.c_str());
    }

    // ---- the sidecar must agree with the library, field for field --------
    CoreManifest manifest;
    if (!read_manifest(manifest_path_for(core.path), manifest, &err)) die(err);
    std::vector<std::string> manifest_warnings;
    const auto diffs = verify_manifest(manifest, core, &manifest_warnings);
    // A capability from a newer revision is not a disagreement (CORE_ABI.md,
    // "Capabilities are declared, never faked"): said, on stderr so
    // --describe's stdout stays its records, and the core runs without it.
    for (const auto& w : manifest_warnings) {
        std::fprintf(stderr, "retro-core-runner: WARN: %s: %s\n",
                     manifest.path.filename().string().c_str(), w.c_str());
    }
    if (!diffs.empty()) {
        std::fprintf(stderr, "retro-core-runner: %s disagrees with the library it describes:\n",
                     manifest.path.string().c_str());
        for (const auto& d : diffs) std::fprintf(stderr, "  %s\n", d.c_str());
        return 2;
    }
    if (!describe) {
        std::printf("manifest: %s agrees (draft revision %ld; runner %u)%s\n",
                    manifest.path.filename().string().c_str(), manifest.draft_revision,
                    RCORE_DRAFT_REVISION, manifest.engine_dirty ? "; engine DIRTY" : "");
    }
    // Describing drives nothing, so an OWNS_LOOP core's declarations are
    // readable too.
    if (!describe && (!(info.capabilities & RCORE_CAP_RUN_FRAME) || !core.api->run_frame)) {
        die("this runner drives RUN_FRAME cores only; the core declares none");
    }

    // ---- data accessories: only what the core declares it takes -----------
    std::vector<retro::runner::DataAccessory> data_accessories =
        retro::runner::vru_accessories(vru_seats);
    data_accessories.insert(data_accessories.end(), requested_accessories.begin(), requested_accessories.end());
    if (const std::string why = retro::runner::check_data_accessories(core, data_accessories, netplay);
        !why.empty()) {
        die(why);
    }
    if (accessory_script && data_accessories.empty()) {
        die("--accessory-script: nothing to feed; bind --vruN or --data-accessory first");
    }

    // ---- the game package: required by a GAME_PACKAGE core, refused otherwise
    // --describe keeps the refusals but not the requirement: the declarations
    // are the core's, read before load, and a package reaches a core only
    // through load(). So a package core describes itself without one.
    const bool wants_package = (info.capabilities & RCORE_CAP_GAME_PACKAGE) != 0;
    std::string pkg_sha;
    if (wants_package && package.empty() && !describe) {
        die(std::string("core '") + info.core_id +
            "' declares game_package: --package <library> (the title's generated code) is required");
    }
    if (!wants_package && !package.empty()) {
        die(std::string("--package: core '") + info.core_id +
            "' does not declare game_package, so it takes no package");
    }
    if (!package.empty()) {
        // The core opens the package itself; this names the file as it stood
        // when the runner looked. A package is identity (docs/CORE_ABI.md,
        // "Netplay"): its hash is logged beside the core's.
        const fs::path pkg = retro::corelink::utf8_path(package);
        std::error_code pec;
        if (!fs::is_regular_file(pkg, pec)) die("--package " + package + ": not a file");
        pkg_sha = file_sha256_hex(pkg);
        if (pkg_sha.empty()) die("--package " + package + ": unreadable");
        if (!describe) std::printf("package: %s sha256 %s\n", package.c_str(), pkg_sha.c_str());
    }

    if (describe) {
        print_description(core);
        return 0;
    }
    if (resolve_mod_plan && (!RCORE_HAS(core.api, rcore_core_api, resolved_mod_plan) ||
                             !core.api->resolved_mod_plan)) {
        die("this core cannot verify its gameplay mod plan");
    }

    // ---- link mode: the hub drives the session -----------------------------
    if (link) {
#if !defined(RETRO_RUNNER_HAVE_SDL3)
        if (gl) die("--gl: this runner was built without SDL3, so it has no GL context to lend");
        void (*lend)(HostSession&) = nullptr;
#else
        void (*lend)(HostSession&) = lend_gl_context;
#endif
        LinkArgs la;
        la.route = route_args;
        la.rom = rom;
        la.package = package;
        la.package_sha256 = pkg_sha;
        la.title_dir = title_dir;
        la.out = out;
        la.gl = gl;
        la.strict = strict;
        la.unpaced = unpaced;
        la.overrides = overrides;
        la.load_state = load_state;
        la.tpak_roms = tpak_roms;
        la.data_accessories = data_accessories;
        la.link_handles = link_handles;
        la.netplay = netplay;
        la.net = net;
        std::fflush(stdout);
        return run_link_mode(core, manifest, la, lend);
    }

    // ---- the session ------------------------------------------------------
    std::uint64_t frame = 0; // the frame being run, 1-based; the input script reads it
    HeadlessSink sink(out, seat0, std::move(script), &frame);
    HostSession session(core, sink);
    for (const auto& d : data_accessories) session.bind_data_accessory(d.seat, d.slot);
    // The accessory script: frame, seat, slot, bytes, TAB-separated, one
    // message per line, fed before the frame it names runs. A line for a
    // (seat, slot) nothing is plugged into is a refusal, as a bad flag is.
    struct AccessoryLine {
        std::uint64_t frame;
        std::uint32_t seat, slot;
        std::string bytes;
    };
    std::vector<AccessoryLine> accessory_lines;
    if (accessory_script) {
        std::ifstream in(*accessory_script);
        if (!in) die("--accessory-script " + accessory_script->string() + ": cannot open");
        std::string line;
        std::uint64_t lineno = 0;
        while (std::getline(in, line)) {
            ++lineno;
            if (!line.empty() && line.back() == '\r') line.pop_back();
            if (line.empty() || line[0] == '#') continue;
            const auto t1 = line.find('\t');
            const auto t2 = t1 == std::string::npos ? t1 : line.find('\t', t1 + 1);
            const auto t3 = t2 == std::string::npos ? t2 : line.find('\t', t2 + 1);
            const std::string at = accessory_script->string() + ":" + std::to_string(lineno);
            if (t3 == std::string::npos) die(at + ": want frame<TAB>seat<TAB>slot<TAB>bytes");
            auto field = [&](const std::string& v) -> std::uint64_t {
                char* end = nullptr;
                const unsigned long long n = std::strtoull(v.c_str(), &end, 10);
                if (v.empty() || *end) die(at + ": not a number: " + v);
                return n;
            };
            AccessoryLine l;
            l.frame = field(line.substr(0, t1));
            l.seat = static_cast<std::uint32_t>(field(line.substr(t1 + 1, t2 - t1 - 1)));
            l.slot = static_cast<std::uint32_t>(field(line.substr(t2 + 1, t3 - t2 - 1)));
            l.bytes = line.substr(t3 + 1);
            if (!session.is_data_accessory(l.seat, l.slot)) {
                die(at + ": nothing is plugged into seat " + std::to_string(l.seat) + " slot " +
                    std::to_string(l.slot));
            }
            accessory_lines.push_back(std::move(l));
        }
    }
    if (!session.set_options(overrides, &err)) die(err);
    std::optional<Route> route;
    if (route_args.active()) {
        route.emplace(core,session,route_args,out);
        if (!route->open(rom,pkg_sha,title_dir,strict)) { route->finish(false); die(route->error()); }
        if (!route->anchored()) session.set_route(&*route);
        if (route->playback()) frames = route->length();
        std::signal(SIGINT,request_route_stop);
        std::signal(SIGTERM,request_route_stop);
    }
    for (const auto& [k, v] : session.options()) {
        if (v) std::printf("option %s = %s\n", k.c_str(), v->c_str());
        else if (list_options) std::printf("option %s unset\n", k.c_str());
    }
    if (gl) {
#if defined(RETRO_RUNNER_HAVE_SDL3)
        lend_gl_context(session);
#else
        die("--gl: this runner was built without SDL3, so it has no GL context to lend");
#endif
    }

    const std::string cache = out.string();
    rcore_init_params ip{};
    ip.struct_size = sizeof ip;
    ip.flags = (strict ? RCORE_INIT_STRICT : 0u) | (netplay ? RCORE_INIT_NETPLAY : 0u);
    ip.system_dir = nullptr;
    ip.cache_dir = cache.c_str();
    NetSession ns;
    if (netplay && !ns.prepare(core, net, ip, &err)) die("netplay: " + err);
    std::uint64_t net_tick = 0;
    if (netplay) {
        // Settled before the core runs: rows from the session, the clock from
        // the agreed epoch.
        session.set_netplay_seat(static_cast<std::uint32_t>(net.slot));
        session.set_input_source([&](std::uint32_t seat, rcore_pad& pad) { pad = ns.seat_pad(seat); });
        session.set_session_clock(net.epoch_s * 1000000ull, [&] { return net_tick; });
    }
    if (const rcore_result rc = core.api->init(session.host_api(), &ip); rc != RCORE_OK) {
        die("init -> " + std::to_string(rc));
    }

    // ---- load: content, the Transfer Pak bindings, host-owned saves ------
    std::vector<rcore_accessory_binding> bindings = retro::runner::transfer_pak_bindings(tpak_roms);
    retro::runner::append_data_accessory_bindings(bindings, data_accessories);
    rcore_load_params lp{};
    lp.struct_size = sizeof lp;
    lp.content_path = rom.c_str();
    lp.content_sha256 = nullptr;
    lp.package_path = package.empty() ? nullptr : package.c_str();
    lp.title_dir = title_dir.c_str();
    lp.accessories = bindings.empty() ? nullptr : bindings.data();
    lp.accessory_count = static_cast<std::uint32_t>(bindings.size());
    const rcore_save_region* regs = nullptr;
    std::uint32_t nregs = 0;
    if (const rcore_result rc = core.api->load(&lp, &regs, &nregs); rc != RCORE_OK) {
        die("load -> " + std::to_string(rc));
    }
    if (resolve_mod_plan) {
        const char* plan = core.api->resolved_mod_plan();
        const std::optional<std::string> value = plan ? std::optional<std::string>(plan) : std::nullopt;
        core.api->unload();
        core.api->deinit();
        if (!value) die("could not verify the selected gameplay mods; see the core log");
        std::printf("mod-plan\t1\t%s\n", value->c_str());
        return 0;
    }
    std::map<std::string, fs::path> save_files;
    // The core names seat N's regions tpakN and tpakN.rtc (docs/CORE_ABI.md).
    for (std::size_t seat = 0; seat < retro::runner::kTransferPakSeats; ++seat) {
        const std::string id = "tpak" + std::to_string(seat + 1);
        if (tpak_saves[seat]) save_files[id] = *tpak_saves[seat];
        if (tpak_rtcs[seat]) save_files[id + ".rtc"] = *tpak_rtcs[seat];
    }
    session.adopt_save_regions(regs, nregs, save_files);
    if (route && !route->initial_saves()) { session.set_route(nullptr); route->finish(false); die(route->error()); }
    if (route) session.set_route(&*route);
    for (const SaveRegion& r : session.save_regions()) {
        std::printf("save region %s: kind=%u seat=%u size=%zu from %s\n", r.id.c_str(), r.kind,
                    r.seat, r.size, r.file ? r.file->string().c_str() : "(none)");
    }

    if (load_state) {
        // An envelope is checked by the load rule; a bare state (what n64lle's
        // gates write) goes to the core as it always did.
        StateKeeper keeper(core, session, rom, pkg_sha, bindings);
        std::uint64_t bytes = 0;
        std::string why;
        if (!keeper.load(*load_state, true, &bytes, &why)) {
            die("--load-state " + load_state->string() + ": " + why);
        }
        std::printf("state: loaded %s (%s, %llu bytes)\n", load_state->string().c_str(),
                    retro::state::is_envelope(*load_state) ? "envelope" : "bare",
                    static_cast<unsigned long long>(bytes));
    }

    // ---- netplay: the driver admits live and replayed frames --------------
    if (netplay) {
        // What every peer must hold identically, beside the core (in build).
        const std::string rom_sha = file_sha256_hex(retro::corelink::utf8_path(rom));
        if (rom_sha.empty()) die("--rom " + rom + ": unreadable");
        net.content.push_back("rom " + rom_sha);
        if (!pkg_sha.empty()) net.content.push_back("package " + pkg_sha);
        session.append_cartridge_save_identity(net.content);
        {
            std::uint32_t n = 0;
            const rcore_option* decl = core.api->options ? core.api->options(&n) : nullptr;
            for (std::uint32_t i = 0; decl && i < n; ++i) {
                if (!(decl[i].flags & RCORE_OPT_FLAG_NETPLAY)) continue;
                const auto it = session.options().find(decl[i].key);
                net.content.push_back(std::string("option ") + decl[i].key + "=" +
                                      (it != session.options().end() && it->second ? *it->second : "(unset)"));
            }
        }
        for (std::size_t seat = 0; seat < retro::runner::kTransferPakSeats; ++seat) {
            if (tpak_roms[seat].empty()) continue;
            const std::string rs = file_sha256_hex(retro::corelink::utf8_path(tpak_roms[seat]));
            const std::string ss = tpak_saves[seat] ? file_sha256_hex(*tpak_saves[seat]) : std::string("none");
            net.content.push_back("tpak" + std::to_string(seat + 1) + " rom " + rs + " save " +
                                  (ss.empty() ? std::string("none") : ss));
        }
        if (!ns.start(core, net, &err, session.cartridge_eeprom())) die("netplay: " + err);
        const std::uint64_t target = frames;
        std::uint64_t live = 0;
        bool quiescing = false, ok_net = true;
        // Each frame's digest as the timeline now stands: a replay of a frame
        // overwrites its live digest. Printed at one frame every peer reaches.
        std::map<std::uint32_t, std::uint64_t> tick_hash;
        std::string end;
        const auto t0 = std::chrono::steady_clock::now();
        while (true) {
            // The local pad for the next frames: the script, on seat 0's terms.
            rcore_pad local{};
            local.struct_size = sizeof local;
            frame = static_cast<std::uint64_t>(ns.tick()) + 1;
            sink.input(0, local);
            ns.stage_local(local);
            const NetSession::Admit a = ns.poll();
            if (a == NetSession::Admit::Stall) {
                end = ns.ended();
                if (!end.empty()) {
                    ok_net = quiescing; // a peer leaving after the drain is the end
                    break;
                }
                // Either peer's stop drains the match on both (rb_driver.h).
                if (ns.drained()) break;
                ns.wait(2);
                continue;
            }
            net_tick = ns.tick();
            const rcore_result rc = a == NetSession::Admit::Live ? core.api->run_frame()
                                                                 : core.api->run_frame_resim();
            if (rc != RCORE_OK) {
                end = std::string("run_frame") + (a == NetSession::Admit::Replay ? "_resim" : "") +
                      " -> " + std::to_string(rc);
                ok_net = false;
                break;
            }
            ns.finish(a);
            if (!(end = ns.ended()).empty()) {
                ok_net = false;
                break;
            }
            if (core.api->state_hash) tick_hash[ns.tick()] = core.api->state_hash();
            if (a == NetSession::Admit::Live) {
                ++live;
                // Count completed simulation ticks; live admissions can repeat
                // ticks discarded by a rollback and overstate actual progress.
                if (ns.tick() >= target && !quiescing) {
                    ns.request_quiesce();
                    quiescing = true;
                }
            }
            if (ns.drained()) break;
        }
        const double secs =
            std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
        const NetStats st = ns.stats();
        {
            std::ofstream hashes(out / "confirmed-hashes.tsv");
            for (const auto& [tick, hash] : tick_hash) {
                if (tick <= st.confirmed_through) hashes << tick << '\t' << std::hex << hash << std::dec << '\n';
            }
        }
        // A frame both peers ran and the digest chain confirmed.
        const std::uint32_t at_tick = target > 20 ? static_cast<std::uint32_t>(target - 20) : 0;
        const auto hit = tick_hash.find(at_tick);
        const std::uint64_t at_hash = hit != tick_hash.end() ? hit->second : 0;
        std::printf("NETPLAY_DONE seat=%d live=%llu replayed=%llu stalls=%llu episodes=%u "
                    "desyncs=%u rtt_ms=%u confirmed_through=%u at_tick=%u at_hash=%016llx "
                    "secs=%.2f%s%s\n",
                    net.slot, static_cast<unsigned long long>(st.live),
                    static_cast<unsigned long long>(st.replayed),
                    static_cast<unsigned long long>(st.stalls), st.episodes, st.desyncs, st.rtt_ms,
                    st.confirmed_through, at_tick, static_cast<unsigned long long>(at_hash), secs,
                    end.empty() ? "" : " ended=", end.c_str());
        ns.shutdown();
        core.api->unload();
        write_ppm(out / "shot.ppm", sink.last, sink.last_w, sink.last_h);
        {
            std::ofstream sm(out / "summary.txt");
            for (const auto& l : sink.summary) sm << l << '\n';
        }
        core.api->deinit();
        return (ok_net && !sink.faults) ? 0 : 1;
    }

    // ---- run --------------------------------------------------------------
    auto run = [&](std::uint64_t from, std::uint64_t to) {
        for (std::uint64_t k = from; k <= to; ++k) {
            frame = k;
            // The script's messages for frame k are what arrived before it:
            // the frame's sequence, the same on a replay of the same frame.
            for (const AccessoryLine& l : accessory_lines) {
                if (l.frame == k) session.queue_accessory_data(l.seat, l.slot, l.bytes.data(), l.bytes.size());
            }
            session.begin_frame_accessories();
            if (route && !route->begin()) return false;
            if (const rcore_result rc = core.api->run_frame(); rc != RCORE_OK) {
                std::fprintf(stderr, "retro-core-runner: run_frame %llu -> %d\n",
                             static_cast<unsigned long long>(k), rc);
                return false;
            }
            if (route && !route->end()) return false;
            if (route && route_stop) break;
        }
        return true;
    };
    bool ok;
    std::string replay_verdict;
    if (!replay_at) {
        ok = run(1, frames);
    } else {
        // DETERMINISTIC + SAVESTATE: serialize after frame K, run to N,
        // restore, run K+1..N again; the second pass must be the first.
        const std::uint64_t k = *replay_at;
        ok = run(1, k);
        const std::uint64_t size = core.api->serialize_size ? core.api->serialize_size() : 0;
        std::vector<std::uint8_t> state(size);
        if (!size || core.api->serialize(state.data(), size) != RCORE_OK) die("serialize failed");
        ok = ok && run(k + 1, frames);
        const std::vector<std::uint8_t> first = sink.last;
        if (core.api->unserialize(state.data(), size) != RCORE_OK) die("unserialize (replay) failed");
        ok = ok && run(k + 1, frames);
        replay_verdict = "REPLAY serialized at frame " + std::to_string(k) + " (" +
                         std::to_string(size) + " bytes), ran to " + std::to_string(frames) +
                         " twice; final frame " + (first == sink.last ? "IDENTICAL" : "DIFFERS");
        std::printf("%s\n", replay_verdict.c_str());
    }

    session.set_route(nullptr);
    if (route && !route->finish(ok && !sink.faults)) {
        std::fprintf(stderr,"route: %s\n",route->error().c_str());
        core.api->unload(); core.api->deinit();
        return route->exit_code();
    }
    core.api->unload();
    write_ppm(out / "shot.ppm", sink.last, sink.last_w, sink.last_h);
    session.persist_save_regions();
    {
        std::ofstream sm(out / "summary.txt");
        for (const auto& l : sink.summary) sm << l << '\n';
    }
    std::printf("runner: %llu frame(s) submitted, %llu audio frame(s) at %u Hz, frame rate %s, "
                "%u bridge event(s), %u fault(s)%s%s\n",
                static_cast<unsigned long long>(sink.frames_seen),
                static_cast<unsigned long long>(sink.audio_frames), sink.audio_hz,
                sink.rate_num ? (std::to_string(sink.rate_num) + "/" + std::to_string(sink.rate_den)).c_str()
                              : "unstated",
                sink.bridges, sink.faults, replay_verdict.empty() ? "" : "; ",
                replay_verdict.c_str());
    core.api->deinit();
    return (!ok || sink.faults) ? 1 : 0;
}
