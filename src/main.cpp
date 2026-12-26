#include "icc_vcgt.hpp"

extern "C" {
#include <wayland-client.h>
#include "wlr-gamma-control-unstable-v1-client-protocol.h"
#ifdef HAVE_SYSTEMD
#include <systemd/sd-bus.h>
#endif
}

#include <cerrno>
#include <csignal>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iostream>
#include <memory>
#include <poll.h>
#include <string>
#include <sys/mman.h>
#include <sys/signalfd.h>
#include <sys/timerfd.h>
#include <unistd.h>
#include <unordered_map>
#include <vector>

namespace {

std::string trim(const std::string& s) {
    const size_t first = s.find_first_not_of(" \t\r\n");
    if (first == std::string::npos) return {};
    const size_t last = s.find_last_not_of(" \t\r\n");
    return s.substr(first, last - first + 1);
}

std::string unquote(const std::string& s) {
    if (s.size() >= 2 &&
        ((s.front() == '"' && s.back() == '"') || (s.front() == '\'' && s.back() == '\''))) {
        return s.substr(1, s.size() - 2);
    }
    return s;
}

std::string expand_tilde(const std::string& path) {
    if (path.size() >= 2 && path[0] == '~' && path[1] == '/') {
        if (const char* home = std::getenv("HOME")) {
            return std::string(home) + path.substr(1);
        }
    }
    return path;
}

std::string default_config_path() {
    if (const char* xdg = std::getenv("XDG_CONFIG_HOME"); xdg && *xdg) {
        return std::string(xdg) + "/wl-gamma-loader.conf";
    }
    if (const char* home = std::getenv("HOME"); home && *home) {
        return std::string(home) + "/.config/wl-gamma-loader.conf";
    }
    return {};
}

bool parse_mapping(const std::string& raw, std::string& out_key, std::string& out_val) {
    const size_t eq = raw.find('=');
    if (eq == std::string::npos) return false;
    out_key = trim(raw.substr(0, eq));
    out_val = expand_tilde(unquote(trim(raw.substr(eq + 1))));
    return !out_key.empty() && !out_val.empty();
}

void load_config_file(const std::string& path,
                      std::unordered_map<std::string, std::string>& profiles,
                      bool required) {
    std::ifstream in(path);
    if (!in) {
        if (required) {
            throw std::runtime_error("Cannot open config file: " + path);
        }
        return;
    }

    std::string line;
    size_t lineno = 0;
    while (std::getline(in, line)) {
        ++lineno;
        std::string t = trim(line);
        if (t.empty() || t[0] == '#') continue;

        std::string key, val;
        if (!parse_mapping(t, key, val)) {
            std::cerr << "Warning: ignoring invalid line " << lineno << " in " << path << "\n";
            continue;
        }
        profiles[key] = val;
    }
}

int create_gamma_fd(const std::vector<uint16_t>& table) {
    const size_t total_bytes = table.size() * sizeof(uint16_t);
    int fd = memfd_create("wl-gamma-loader", MFD_CLOEXEC);
    if (fd < 0) {
        std::cerr << "memfd_create failed: " << std::strerror(errno) << "\n";
        return -1;
    }

    const uint8_t* ptr = reinterpret_cast<const uint8_t*>(table.data());
    size_t written = 0;
    while (written < total_bytes) {
        ssize_t n = write(fd, ptr + written, total_bytes - written);
        if (n < 0) {
            if (errno == EINTR) continue;
            std::cerr << "write(memfd) failed: " << std::strerror(errno) << "\n";
            close(fd);
            return -1;
        }
        written += static_cast<size_t>(n);
    }

    if (lseek(fd, 0, SEEK_SET) < 0) {
        std::cerr << "lseek(memfd) failed: " << std::strerror(errno) << "\n";
        close(fd);
        return -1;
    }
    return fd;
}

struct App;

struct Output {
    App* app = nullptr;
    uint32_t global_id = 0;
    wl_output* wl_out = nullptr;
    zwlr_gamma_control_v1* gamma_ctrl = nullptr;

    std::string name;
    std::string description;
    uint32_t gamma_size = 0;
    bool done = false;
    bool gamma_applied = false;

    void release_gamma() {
        if (gamma_ctrl) {
            zwlr_gamma_control_v1_destroy(gamma_ctrl);
            gamma_ctrl = nullptr;
        }
        gamma_size = 0;
        gamma_applied = false;
    }

    ~Output() {
        release_gamma();
        if (wl_out) {
            wl_output_destroy(wl_out);
            wl_out = nullptr;
        }
    }
};

struct App {
    wl_display* display = nullptr;
    wl_registry* registry = nullptr;
    zwlr_gamma_control_manager_v1* gamma_mgr = nullptr;

    std::vector<std::unique_ptr<Output>> outputs;
    std::unordered_map<std::string, std::string> profile_paths;
    std::unordered_map<std::string, VcgtCurve> loaded_curves;

    std::string config_path;
    bool config_explicit = false;
    std::vector<std::pair<std::string, std::string>> cli_mappings;

    bool list_only = false;
    bool verbose = false;
    bool watch_sleep = true;
    int resume_timer_fd = -1;
#ifdef HAVE_SYSTEMD
    sd_bus* sys_bus = nullptr;
    sd_bus_slot* sleep_slot = nullptr;
#endif

    void reload_profiles() {
        std::unordered_map<std::string, std::string> new_paths;
        if (!config_path.empty()) {
            load_config_file(config_path, new_paths, config_explicit);
        }
        for (const auto& [k, v] : cli_mappings) {
            new_paths[k] = v;
        }

        std::unordered_map<std::string, VcgtCurve> new_curves;
        for (const auto& [out_name, icc_path] : new_paths) {
            try {
                VcgtCurve curve = load_icc_vcgt(icc_path);
                if (verbose) {
                    std::cout << "Loaded [" << out_name << "] <- " << icc_path
                              << " (" << curve.source_info << ")\n";
                }
                new_curves[out_name] = std::move(curve);
            } catch (const std::exception& e) {
                std::cerr << "Error loading profile for '" << out_name << "': " << e.what() << "\n";
            }
        }

        profile_paths = std::move(new_paths);
        loaded_curves = std::move(new_curves);
    }

    const VcgtCurve* find_curve(const std::string& output_name) const {
        if (auto it = loaded_curves.find(output_name); it != loaded_curves.end()) {
            return &it->second;
        }
        if (auto it = loaded_curves.find("*"); it != loaded_curves.end()) {
            return &it->second;
        }
        return nullptr;
    }

    void request_gamma_for(Output& out);
    void apply_gamma_to(Output& out);

    void reapply_all() {
        for (auto& out : outputs) {
            out->release_gamma();
            if (out->done) {
                request_gamma_for(*out);
            }
        }
    }

    ~App() {
        if (resume_timer_fd >= 0) {
            close(resume_timer_fd);
            resume_timer_fd = -1;
        }
#ifdef HAVE_SYSTEMD
        if (sleep_slot) sd_bus_slot_unref(sleep_slot);
        if (sys_bus) sd_bus_unref(sys_bus);
#endif
        outputs.clear();
        if (gamma_mgr) zwlr_gamma_control_manager_v1_destroy(gamma_mgr);
        if (registry) wl_registry_destroy(registry);
        if (display) wl_display_disconnect(display);
    }
};

void gamma_handle_size(void* data, zwlr_gamma_control_v1*, uint32_t size) {
    auto* out = static_cast<Output*>(data);
    out->gamma_size = size;
    if (!out->app->list_only) {
        out->app->apply_gamma_to(*out);
    }
}

void gamma_handle_failed(void* data, zwlr_gamma_control_v1*) {
    auto* out = static_cast<Output*>(data);
    std::cerr << "Gamma control failed or revoked for output '" << out->name << "'\n";
    out->release_gamma();
}

const zwlr_gamma_control_v1_listener kGammaListener = {
    .gamma_size = gamma_handle_size,
    .failed = gamma_handle_failed,
};

void App::request_gamma_for(Output& out) {
    if (!gamma_mgr || out.gamma_ctrl) return;
    if (!list_only && !find_curve(out.name)) {
        if (verbose) {
            std::cout << "No profile configured for output '" << out.name << "', skipping\n";
        }
        return;
    }
    out.gamma_ctrl = zwlr_gamma_control_manager_v1_get_gamma_control(gamma_mgr, out.wl_out);
    zwlr_gamma_control_v1_add_listener(out.gamma_ctrl, &kGammaListener, &out);
}

void App::apply_gamma_to(Output& out) {
    if (!out.gamma_ctrl || out.gamma_size < 2) return;
    const VcgtCurve* curve = find_curve(out.name);
    if (!curve) return;

    try {
        auto table = curve->resample(out.gamma_size);
        int fd = create_gamma_fd(table);
        if (fd < 0) return;

        zwlr_gamma_control_v1_set_gamma(out.gamma_ctrl, fd);
        close(fd);
        out.gamma_applied = true;

        std::cout << "Applied gamma to " << out.name
                  << " (LUT size=" << out.gamma_size
                  << ", " << curve->source_info << ")\n";
    } catch (const std::exception& e) {
        std::cerr << "Failed to apply gamma to '" << out.name << "': " << e.what() << "\n";
    }
}

void output_handle_geometry(void*, wl_output*, int32_t, int32_t, int32_t, int32_t,
                            int32_t, const char*, const char*, int32_t) {}
void output_handle_mode(void*, wl_output*, uint32_t, int32_t, int32_t, int32_t) {}
void output_handle_scale(void*, wl_output*, int32_t) {}

void output_handle_name(void* data, wl_output*, const char* name) {
    auto* out = static_cast<Output*>(data);
    out->name = name ? name : "";
}

void output_handle_description(void* data, wl_output*, const char* desc) {
    auto* out = static_cast<Output*>(data);
    out->description = desc ? desc : "";
}

void output_handle_done(void* data, wl_output*) {
    auto* out = static_cast<Output*>(data);
    out->done = true;
    out->app->request_gamma_for(*out);
}

const wl_output_listener kOutputListener = {
    .geometry = output_handle_geometry,
    .mode = output_handle_mode,
    .done = output_handle_done,
    .scale = output_handle_scale,
    .name = output_handle_name,
    .description = output_handle_description,
};

void registry_handle_global(void* data, wl_registry* reg, uint32_t id,
                            const char* interface, uint32_t version) {
    auto* app = static_cast<App*>(data);

    if (std::strcmp(interface, zwlr_gamma_control_manager_v1_interface.name) == 0) {
        app->gamma_mgr = static_cast<zwlr_gamma_control_manager_v1*>(
            wl_registry_bind(reg, id, &zwlr_gamma_control_manager_v1_interface, 1));
    } else if (std::strcmp(interface, wl_output_interface.name) == 0) {
        auto out = std::make_unique<Output>();
        out->app = app;
        out->global_id = id;
        const uint32_t bind_ver = std::min<uint32_t>(version, 4);
        out->wl_out = static_cast<wl_output*>(
            wl_registry_bind(reg, id, &wl_output_interface, bind_ver));
        wl_output_add_listener(out->wl_out, &kOutputListener, out.get());
        app->outputs.push_back(std::move(out));
    }
}

void registry_handle_global_remove(void* data, wl_registry*, uint32_t id) {
    auto* app = static_cast<App*>(data);
    for (auto it = app->outputs.begin(); it != app->outputs.end(); ++it) {
        if ((*it)->global_id == id) {
            if (app->verbose) {
                std::cout << "Output disconnected: " << (*it)->name << "\n";
            }
            app->outputs.erase(it);
            return;
        }
    }
}

const wl_registry_listener kRegistryListener = {
    .global = registry_handle_global,
    .global_remove = registry_handle_global_remove,
};

void print_usage(const char* prog) {
    std::cout << "Usage: " << prog << " [OPTIONS] [OUTPUT=PROFILE.icc ...]\n\n"
              << "Load ICC VCGT calibration curves onto Wayland outputs via wlr-gamma-control.\n\n"
              << "Options:\n"
              << "  -c, --config FILE   Read output=profile mappings from FILE\n"
              << "                      (default: ~/.config/wl-gamma-loader.conf when no args given)\n"
              << "  -l, --list          List connected Wayland outputs and gamma LUT sizes, then exit\n"
#ifdef HAVE_SYSTEMD
              << "      --no-sleep-watch  Do not watch logind PrepareForSleep for resume reapply\n"
#endif
              << "  -v, --verbose       Enable verbose logging\n"
              << "  -h, --help          Show this help message\n\n"
              << "Examples:\n"
              << "  " << prog << " -l\n"
              << "  " << prog << " DP-1=\"~/.local/share/icc/monitor.icc\" eDP-1=\"~/.local/share/icc/laptop.icc\"\n"
              << "  " << prog << " -c ~/.config/wl-gamma-loader.conf\n\n"
              << "Signals:\n"
              << "  SIGHUP              Reload config/ICC files and reapply gamma tables\n"
              << "  SIGINT / SIGTERM    Restore original gamma tables and exit\n";
}

#ifdef HAVE_SYSTEMD
int on_prepare_for_sleep(sd_bus_message* msg, void* userdata, sd_bus_error*) {
    auto* app = static_cast<App*>(userdata);
    int going_to_sleep = 0;
    if (sd_bus_message_read(msg, "b", &going_to_sleep) < 0) {
        return 0;
    }
    if (!going_to_sleep && app->resume_timer_fd >= 0) {
        if (app->verbose) {
            std::cout << "System resumed from sleep, scheduling gamma reapply...\n";
        }
        itimerspec ts{};
        ts.it_value.tv_sec = 1;
        timerfd_settime(app->resume_timer_fd, 0, &ts, nullptr);
    }
    return 0;
}
#endif

} // namespace

int main(int argc, char** argv) {
    std::cout << std::unitbuf;
    App app;

    for (int i = 1; i < argc; ++i) {
        std::string arg = argv[i];
        if (arg == "-h" || arg == "--help") {
            print_usage(argv[0]);
            return 0;
        } else if (arg == "-l" || arg == "--list") {
            app.list_only = true;
        } else if (arg == "-v" || arg == "--verbose") {
            app.verbose = true;
        } else if (arg == "--no-sleep-watch") {
            app.watch_sleep = false;
        } else if (arg == "-c" || arg == "--config") {
            if (i + 1 >= argc) {
                std::cerr << "Error: " << arg << " requires a file path\n";
                return 1;
            }
            app.config_path = expand_tilde(argv[++i]);
            app.config_explicit = true;
        } else if (!arg.empty() && arg[0] == '-') {
            std::cerr << "Unknown option: " << arg << "\n";
            return 1;
        } else {
            std::string key, val;
            if (!parse_mapping(arg, key, val)) {
                std::cerr << "Invalid mapping (expected OUTPUT=PROFILE.icc): " << arg << "\n";
                return 1;
            }
            app.cli_mappings.emplace_back(std::move(key), std::move(val));
        }
    }

    if (!app.list_only) {
        if (app.config_path.empty() && app.cli_mappings.empty()) {
            app.config_path = default_config_path();
        }
        try {
            app.reload_profiles();
        } catch (const std::exception& e) {
            std::cerr << "Error: " << e.what() << "\n";
            return 1;
        }

        if (app.loaded_curves.empty()) {
            std::cerr << "No valid ICC profiles loaded. Use -h for usage or create "
                      << default_config_path() << "\n";
            return 1;
        }
    }

    app.display = wl_display_connect(nullptr);
    if (!app.display) {
        std::cerr << "Failed to connect to Wayland display\n";
        return 1;
    }

    app.registry = wl_display_get_registry(app.display);
    wl_registry_add_listener(app.registry, &kRegistryListener, &app);

    // Roundtrip 1: discover globals (gamma manager + outputs)
    wl_display_roundtrip(app.display);
    if (!app.gamma_mgr) {
        std::cerr << "Compositor does not support zwlr_gamma_control_manager_v1\n";
        return 1;
    }

    // Roundtrip 2: receive wl_output names/done -> requests gamma controls
    wl_display_roundtrip(app.display);
    // Request gamma for any outputs that received done before gamma_mgr was bound
    for (auto& out : app.outputs) {
        if (out->done && !out->gamma_ctrl) {
            app.request_gamma_for(*out);
        }
    }
    // Roundtrip 3: receive gamma_size events and apply tables
    wl_display_roundtrip(app.display);

    if (app.list_only) {
        for (const auto& out : app.outputs) {
            std::cout << out->name
                      << "\tgamma_size=" << out->gamma_size
                      << "\tdescription=\"" << out->description << "\"\n";
        }
        return 0;
    }

    // Set up signal handling via signalfd for clean exit and SIGHUP reload
    sigset_t mask;
    sigemptyset(&mask);
    sigaddset(&mask, SIGINT);
    sigaddset(&mask, SIGTERM);
    sigaddset(&mask, SIGHUP);
    if (sigprocmask(SIG_BLOCK, &mask, nullptr) < 0) {
        std::cerr << "sigprocmask failed: " << std::strerror(errno) << "\n";
        return 1;
    }

    int sig_fd = signalfd(-1, &mask, SFD_CLOEXEC);
    if (sig_fd < 0) {
        std::cerr << "signalfd failed: " << std::strerror(errno) << "\n";
        return 1;
    }

#ifdef HAVE_SYSTEMD
    if (app.watch_sleep) {
        int r = sd_bus_open_system(&app.sys_bus);
        if (r >= 0) {
            r = sd_bus_match_signal(
                app.sys_bus,
                &app.sleep_slot,
                "org.freedesktop.login1",
                "/org/freedesktop/login1",
                "org.freedesktop.login1.Manager",
                "PrepareForSleep",
                on_prepare_for_sleep,
                &app);
        }
        if (r < 0) {
            std::cerr << "Warning: failed to subscribe to logind PrepareForSleep: "
                      << std::strerror(-r) << "\n";
            if (app.sleep_slot) {
                sd_bus_slot_unref(app.sleep_slot);
                app.sleep_slot = nullptr;
            }
            if (app.sys_bus) {
                sd_bus_unref(app.sys_bus);
                app.sys_bus = nullptr;
            }
        } else {
            app.resume_timer_fd = timerfd_create(CLOCK_MONOTONIC, TFD_CLOEXEC | TFD_NONBLOCK);
            if (app.resume_timer_fd < 0) {
                std::cerr << "Warning: timerfd_create failed: " << std::strerror(errno) << "\n";
            } else if (app.verbose) {
                std::cout << "Watching logind PrepareForSleep for resume reapply\n";
            }
        }
    }
#endif

    int wl_fd = wl_display_get_fd(app.display);
    bool running = true;

    while (running) {
        while (wl_display_prepare_read(app.display) != 0) {
            if (wl_display_dispatch_pending(app.display) < 0) {
                running = false;
                break;
            }
        }
        if (!running) break;

        if (wl_display_flush(app.display) < 0 && errno != EAGAIN) {
            wl_display_cancel_read(app.display);
            break;
        }

        pollfd fds[4]{};
        nfds_t nfds = 0;
        const size_t wl_idx = nfds++;
        fds[wl_idx] = {.fd = wl_fd, .events = POLLIN, .revents = 0};
        const size_t sig_idx = nfds++;
        fds[sig_idx] = {.fd = sig_fd, .events = POLLIN, .revents = 0};

#ifdef HAVE_SYSTEMD
        size_t bus_idx = 0;
        bool have_bus = false;
        if (app.sys_bus) {
            int bus_fd = sd_bus_get_fd(app.sys_bus);
            if (bus_fd >= 0) {
                int ev = sd_bus_get_events(app.sys_bus);
                short rev = 0;
                if (ev & POLLIN) rev |= POLLIN;
                if (ev & POLLOUT) rev |= POLLOUT;
                bus_idx = nfds++;
                fds[bus_idx] = {.fd = bus_fd, .events = rev, .revents = 0};
                have_bus = true;
            }
        }
        size_t timer_idx = 0;
        bool have_timer = false;
        if (app.resume_timer_fd >= 0) {
            timer_idx = nfds++;
            fds[timer_idx] = {.fd = app.resume_timer_fd, .events = POLLIN, .revents = 0};
            have_timer = true;
        }
#endif

        int ret = poll(fds, nfds, -1);
        if (ret < 0) {
            wl_display_cancel_read(app.display);
            if (errno == EINTR) continue;
            break;
        }

        if (fds[wl_idx].revents & POLLIN) {
            if (wl_display_read_events(app.display) < 0 ||
                wl_display_dispatch_pending(app.display) < 0) {
                break;
            }
        } else {
            wl_display_cancel_read(app.display);
            if (fds[wl_idx].revents & (POLLERR | POLLHUP)) {
                break;
            }
        }

        if (fds[sig_idx].revents & POLLIN) {
            signalfd_siginfo info{};
            if (read(sig_fd, &info, sizeof(info)) == sizeof(info)) {
                if (info.ssi_signo == SIGHUP) {
                    if (app.verbose) {
                        std::cout << "Received SIGHUP, reloading profiles...\n";
                    }
                    try {
                        app.reload_profiles();
                        app.reapply_all();
                    } catch (const std::exception& e) {
                        std::cerr << "Reload error: " << e.what() << "\n";
                    }
                } else {
                    running = false;
                }
            }
        }

#ifdef HAVE_SYSTEMD
        if (have_bus && (fds[bus_idx].revents != 0)) {
            while (sd_bus_process(app.sys_bus, nullptr) > 0) {}
        }
        if (have_timer && (fds[timer_idx].revents & POLLIN)) {
            uint64_t expirations = 0;
            if (read(app.resume_timer_fd, &expirations, sizeof(expirations)) == sizeof(expirations)) {
                if (app.verbose) {
                    std::cout << "Reapplying gamma tables after resume\n";
                }
                app.reapply_all();
            }
        }
#endif
    }

    close(sig_fd);
    return 0;
}
