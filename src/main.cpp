#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include <wayland-client.h>
#include <json-c/json.h>

#include <algorithm>
#include <cerrno>
#include <cmath>
#include <csignal>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <fcntl.h>
#include <getopt.h>
#include <initializer_list>
#include <poll.h>
#include <sys/file.h>
#include <sys/prctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/timerfd.h>
#include <sys/types.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>

#include <string>
#include <utility>
#include <vector>

namespace {

constexpr int kMinKelvin = 1000;
constexpr int kMaxKelvin = 20000;
constexpr int kDefaultKelvin = 3000;
constexpr int kDefaultDayKelvin = 6500;
constexpr int kDefaultNightKelvin = 3000;
constexpr int kMinGamma = 0;
constexpr int kMaxGamma = 200;
constexpr int kDefaultGamma = 100;
constexpr int kMaxProfiles = 64;
constexpr int kStep = 100;
constexpr int kFadeMs = 350;
constexpr int kFrameMs = 16;
constexpr int kRequestTimeoutMs = 2000;
constexpr size_t kMaxPendingClients = 64;
constexpr size_t kMaxSubscribers = 64;
constexpr int kProtocolVersion = 1;
constexpr const char* kVersion = "1.1.0";
constexpr const char* kFormat = "wshift/1";

static bool g_log_config_warnings = false;
static void append_log_line(const std::string& message);
#ifdef JSON_C_TO_STRING_NOSLASHESCAPE
constexpr int kJsonUnescaped = JSON_C_TO_STRING_NOSLASHESCAPE;
#else
constexpr int kJsonUnescaped = 0;
#endif
constexpr int kJsonFlags = JSON_C_TO_STRING_PLAIN | kJsonUnescaped;
#ifdef JSON_C_TO_STRING_PRETTY
constexpr int kConfigJsonFlags = JSON_C_TO_STRING_PRETTY | kJsonUnescaped;
#else
constexpr int kConfigJsonFlags = kJsonFlags;
#endif

// ---- hyprland-ctm-control-v1, hand-written client interface ----------------

static const wl_interface* ctm_set_types[] = {
    &wl_output_interface, nullptr, nullptr, nullptr, nullptr,
    nullptr, nullptr, nullptr, nullptr, nullptr,
};

static const wl_message ctm_requests[] = {
    {"set_ctm_for_output", "o" "fffffffff", ctm_set_types},
    {"commit", "", nullptr},
    {"destroy", "", nullptr},
};

static const wl_message ctm_events[] = {
    {"blocked", "", nullptr},
};

static const wl_interface hyprland_ctm_control_manager_v1_interface = {
    "hyprland_ctm_control_manager_v1", 2, 3, ctm_requests, 1, ctm_events,
};

// ---- color math ------------------------------------------------------------

struct Matrix {
    double m[9];
};

static Matrix identity_matrix() {
    Matrix x{};
    x.m[0] = x.m[4] = x.m[8] = 1.0;
    return x;
}

static double clampd(double v, double lo, double hi) {
    return v < lo ? lo : (v > hi ? hi : v);
}

// Standard Kelvin-to-RGB approximation.
static Matrix kelvin_matrix(int kelvin, int gamma_percent) {
    const double temp = kelvin / 100.0;
    double r = 1.0, g = 1.0, b = 1.0;

    if (temp <= 66.0) {
        r = 255.0;
        g = clampd(99.4708025861 * std::log(temp) - 161.1195681661, 0.0, 255.0);
        if (temp <= 19.0)
            b = 0.0;
        else
            b = clampd(std::log(temp - 10.0) * 138.5177312231 - 305.0447927307, 0.0, 255.0);
    } else {
        r = clampd(329.698727446 * std::pow(temp - 60.0, -0.1332047592), 0.0, 255.0);
        g = clampd(288.1221695283 * std::pow(temp - 60.0, -0.0755148492), 0.0, 255.0);
        b = 255.0;
    }

    const double gain = gamma_percent / 100.0;
    Matrix out = identity_matrix();
    out.m[0] = r / 255.0 * gain;
    out.m[4] = g / 255.0 * gain;
    out.m[8] = b / 255.0 * gain;
    return out;
}

static bool matrix_equal(const Matrix& a, const Matrix& b) {
    for (int i = 0; i < 9; i++)
        if (std::fabs(a.m[i] - b.m[i]) > 1e-9)
            return false;
    return true;
}

// ---- JSON helpers ----------------------------------------------------------

static void json_add(json_object* obj, const char* key, json_object* value) {
    json_object_object_add(obj, key, value);
}

static int json_int(json_object* o, const char* key, int fallback) {
    json_object* v = nullptr;
    if (o && json_object_object_get_ex(o, key, &v) && json_object_is_type(v, json_type_int))
        return json_object_get_int(v);
    return fallback;
}

static bool json_bool(json_object* o, const char* key, bool fallback) {
    json_object* v = nullptr;
    if (o && json_object_object_get_ex(o, key, &v) && json_object_is_type(v, json_type_boolean))
        return json_object_get_boolean(v) != 0;
    return fallback;
}

static bool json_string_value(json_object* o, const char* key, std::string& out) {
    json_object* v = nullptr;
    if (!o || !json_object_object_get_ex(o, key, &v) || !json_object_is_type(v, json_type_string))
        return false;
    out.assign(json_object_get_string(v), static_cast<size_t>(json_object_get_string_len(v)));
    return true;
}

static void config_warn(const std::string& message) {
    std::fprintf(stderr, "wshift: config: %s\n", message.c_str());
    if (g_log_config_warnings)
        append_log_line("config: " + message);
}

static std::string config_field_path(const std::string& base, const char* key) {
    return base.empty() ? std::string(key) : base + "." + key;
}

static std::string printable_key(const char* key) {
    std::string out;
    if (!key)
        return out;
    for (const unsigned char c : std::string(key)) {
        if (c < 0x20 || c == 0x7f)
            out.push_back('?');
        else
            out.push_back(static_cast<char>(c));
    }
    return out;
}

static void warn_unknown_config_keys(json_object* obj, const std::string& base,
                                     std::initializer_list<const char*> allowed) {
    if (!obj || !json_object_is_type(obj, json_type_object))
        return;
    json_object_object_foreach(obj, key, value) {
        (void)value;
        bool known = false;
        for (const char* candidate : allowed) {
            if (std::strcmp(key, candidate) == 0) {
                known = true;
                break;
            }
        }
        if (!known) {
            const std::string safe_key = printable_key(key);
            config_warn("unknown key '" + config_field_path(base, safe_key.c_str()) + "'; ignoring");
        }
    }
}

static bool config_bool_value(json_object* obj, const char* key, const std::string& base,
                              bool fallback) {
    json_object* value = nullptr;
    if (!obj || !json_object_object_get_ex(obj, key, &value))
        return fallback;
    if (!json_object_is_type(value, json_type_boolean)) {
        config_warn("key '" + config_field_path(base, key) + "' must be a boolean; ignoring");
        return fallback;
    }
    return json_object_get_boolean(value) != 0;
}

static int config_int_value(json_object* obj, const char* key, const std::string& base,
                            int fallback, int low, int high) {
    json_object* value = nullptr;
    if (!obj || !json_object_object_get_ex(obj, key, &value))
        return fallback;
    if (!json_object_is_type(value, json_type_int)) {
        config_warn("key '" + config_field_path(base, key) + "' must be an integer; ignoring");
        return fallback;
    }
    const int parsed = json_object_get_int(value);
    if (parsed < low || parsed > high) {
        config_warn("key '" + config_field_path(base, key) + "' is out of range; clamping");
        return std::clamp(parsed, low, high);
    }
    return parsed;
}

// ---- config ---------------------------------------------------------------

struct Profile {
    std::string name;
    int start = 0;
    int end = 0;
    int temperature = kDefaultKelvin;
    int gamma = kDefaultGamma;
};

struct Schedule {
    bool enabled = false;
    std::vector<Profile> profiles;
};

static Schedule default_schedule() {
    return {false, {
        {"day", 7 * 60, 19 * 60, kDefaultDayKelvin, kDefaultGamma},
        {"night", 19 * 60, 7 * 60, kDefaultNightKelvin, kDefaultGamma},
    }};
}

struct Config {
    bool enabled = false;
    int temperature = kDefaultKelvin;
    int gamma = kDefaultGamma;
    Schedule schedule = default_schedule();
    bool schedule_present = false;
    std::string schedule_error;
};

static bool parse_hhmm(const std::string& text, int& out) {
    if (text.size() != 5 || text[2] != ':')
        return false;
    const int digits[4] = {0, 1, 3, 4};
    for (int i : digits) {
        if (text[static_cast<size_t>(i)] < '0' || text[static_cast<size_t>(i)] > '9')
            return false;
    }
    const int hour = (text[0] - '0') * 10 + (text[1] - '0');
    const int minute = (text[3] - '0') * 10 + (text[4] - '0');
    if (hour > 23 || minute > 59)
        return false;
    out = hour * 60 + minute;
    return true;
}

static bool has_control_chars(const std::string& text) {
    for (const unsigned char c : text) {
        if (c < 0x20 || c == 0x7f)
            return true;
    }
    return false;
}

static std::string format_hhmm(int minutes) {
    if (minutes < 0)
        minutes = 0;
    if (minutes > 23 * 60 + 59)
        minutes = 23 * 60 + 59;
    char buf[8];
    std::snprintf(buf, sizeof(buf), "%02d:%02d", minutes / 60, minutes % 60);
    return std::string(buf);
}

static std::string format_boundary(int minutes) {
    if (minutes >= 24 * 60)
        return "24:00";
    return format_hhmm(minutes);
}

struct Interval {
    int start = 0;
    int end = 0;
};

static int profile_intervals(const Profile& profile, Interval out[2]) {
    if (profile.start == profile.end)
        return 0;
    if (profile.start < profile.end) {
        out[0] = {profile.start, profile.end};
        return 1;
    }
    out[0] = {profile.start, 24 * 60};
    out[1] = {0, profile.end};
    return 2;
}

static bool validate_profiles(const std::vector<Profile>& profiles, std::string& err) {
    if (profiles.size() > static_cast<size_t>(kMaxProfiles)) {
        err = "at most 64 profiles are allowed";
        return false;
    }
    for (size_t i = 0; i < profiles.size(); i++) {
        const Profile& profile = profiles[i];
        if (profile.name.empty()) {
            err = "profile name must not be empty";
            return false;
        }
        if (profile.name.size() > 64) {
            err = "profile name must be 64 characters or fewer";
            return false;
        }
        if (has_control_chars(profile.name)) {
            err = "profile name must not contain control characters";
            return false;
        }
        if (profile.start == profile.end) {
            err = "profile '" + profile.name + "' must have different start and end times";
            return false;
        }
        if (profile.temperature < kMinKelvin || profile.temperature > kMaxKelvin) {
            err = "temperature must be between 1000 and 20000 K";
            return false;
        }
        if (profile.gamma < kMinGamma || profile.gamma > kMaxGamma) {
            err = "gamma must be between 0 and 200";
            return false;
        }
        for (size_t j = 0; j < i; j++) {
            if (profiles[j].name == profile.name) {
                err = "duplicate profile name '" + profile.name + "'";
                return false;
            }
        }
    }

    for (size_t i = 0; i < profiles.size(); i++) {
        Interval a[2];
        const int a_count = profile_intervals(profiles[i], a);
        for (size_t j = i + 1; j < profiles.size(); j++) {
            Interval b[2];
            const int b_count = profile_intervals(profiles[j], b);
            for (int x = 0; x < a_count; x++) {
                for (int y = 0; y < b_count; y++) {
                    const int lo = std::max(a[x].start, b[y].start);
                    const int hi = std::min(a[x].end, b[y].end);
                    if (lo < hi) {
                        err = "profile '" + profiles[i].name + "' overlaps '" + profiles[j].name +
                              "' between " + format_boundary(lo) + " and " + format_boundary(hi);
                        return false;
                    }
                }
            }
        }
    }
    return true;
}

static std::string runtime_dir() {
    const char* xdg = std::getenv("XDG_RUNTIME_DIR");
    if (xdg && *xdg)
        return xdg;
    return "/tmp/wshift-" + std::to_string(static_cast<long long>(getuid()));
}

static std::string socket_path() {
    return runtime_dir() + "/wshift.sock";
}

static std::string daemon_lock_path() {
    return runtime_dir() + "/wshift.lock";
}

static std::string startup_error_path() {
    return runtime_dir() + "/wshift.startup-error";
}

static std::string config_dir_path() {
    const char* xdg = std::getenv("XDG_CONFIG_HOME");
    if (xdg && *xdg)
        return std::string(xdg) + "/wshift";
    const char* home = std::getenv("HOME");
    if (home && *home)
        return std::string(home) + "/.config/wshift";
    return runtime_dir() + "/wshift-config";
}

static std::string config_path() {
    return config_dir_path() + "/config.json";
}

static std::string cache_dir_path() {
    const char* xdg = std::getenv("XDG_CACHE_HOME");
    if (xdg && *xdg)
        return xdg;
    const char* home = std::getenv("HOME");
    if (home && *home)
        return std::string(home) + "/.cache";
    return runtime_dir();
}

static std::string log_path() {
    return cache_dir_path() + "/wshift.log";
}

static bool mkdir_p(const std::string& path, mode_t mode) {
    if (path.empty())
        return false;
    std::string cur;
    size_t pos = 0;
    if (path[0] == '/') {
        cur = "/";
        pos = 1;
    }
    while (pos <= path.size()) {
        size_t next = path.find('/', pos);
        std::string part = path.substr(pos, next == std::string::npos ? std::string::npos : next - pos);
        if (!part.empty()) {
            if (cur.empty())
                cur = part;
            else if (cur == "/")
                cur += part;
            else
                cur += "/" + part;
            if (mkdir(cur.c_str(), mode) < 0 && errno != EEXIST)
                return false;
        }
        if (next == std::string::npos)
            break;
        pos = next + 1;
    }
    return true;
}

static void append_log_line(const std::string& message) {
    static int log_fd = -1;
    if (log_fd < 0) {
        const std::string dir = cache_dir_path();
        if (!mkdir_p(dir, 0700))
            return;
        log_fd = open(log_path().c_str(), O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0600);
        if (log_fd < 0)
            return;
        (void)fchmod(log_fd, 0600);
    }

    char stamp[32] = "";
    const std::time_t now = std::time(nullptr);
    struct tm local{};
    if (localtime_r(&now, &local) &&
        std::strftime(stamp, sizeof(stamp), "%Y-%m-%d %H:%M:%S", &local) == 0)
        stamp[0] = '\0';

    std::string line;
    if (stamp[0])
        line = std::string(stamp) + " ";
    line += message;
    line.push_back('\n');

    size_t off = 0;
    while (off < line.size()) {
        const ssize_t n = write(log_fd, line.data() + off, line.size() - off);
        if (n < 0) {
            if (errno == EINTR)
                continue;
            return;
        }
        if (n == 0)
            return;
        off += static_cast<size_t>(n);
    }
}

static void daemon_log(const std::string& message) {
    std::fprintf(stderr, "wshift: %s\n", message.c_str());
    append_log_line(message);
}

static void read_profile_numbers(json_object* obj, Profile& profile, const std::string& base) {
    if (!obj || !json_object_is_type(obj, json_type_object))
        return;
    profile.temperature = config_int_value(obj, "temperature", base, profile.temperature, kMinKelvin, kMaxKelvin);
    profile.gamma = config_int_value(obj, "gamma", base, profile.gamma, kMinGamma, kMaxGamma);
}

static bool profile_from_json(json_object* obj, Profile& profile, std::string& err, const std::string& base) {
    if (!obj || !json_object_is_type(obj, json_type_object)) {
        err = "each profile must be an object";
        return false;
    }
    warn_unknown_config_keys(obj, base, {"name", "start", "end", "temperature", "gamma"});
    std::string name;
    if (!json_string_value(obj, "name", name) || name.empty()) {
        err = "profile name is required";
        return false;
    }
    if (name.size() > 64) {
        err = "profile name must be 64 characters or fewer";
        return false;
    }
    if (has_control_chars(name)) {
        err = "profile name must not contain control characters";
        return false;
    }
    profile.name = name;

    std::string text;
    if (!json_string_value(obj, "start", text) || !parse_hhmm(text, profile.start)) {
        err = "profile '" + name + "' has an invalid start time";
        return false;
    }
    if (!json_string_value(obj, "end", text) || !parse_hhmm(text, profile.end)) {
        err = "profile '" + name + "' has an invalid end time";
        return false;
    }
    if (profile.start == profile.end) {
        err = "profile '" + name + "' must have different start and end times";
        return false;
    }

    read_profile_numbers(obj, profile, base);
    if (profile.temperature < kMinKelvin || profile.temperature > kMaxKelvin) {
        err = "temperature must be between 1000 and 20000 K";
        return false;
    }
    if (profile.gamma < kMinGamma || profile.gamma > kMaxGamma) {
        err = "gamma must be between 0 and 200";
        return false;
    }
    return true;
}

static bool only_json_whitespace(const char* text, size_t start, size_t size) {
    if (start > size)
        return false;
    for (size_t i = start; i < size; i++) {
        const char c = text[i];
        if (c != ' ' && c != '\t' && c != '\n' && c != '\r')
            return false;
    }
    return true;
}

static constexpr size_t kMaxConfigBytes = 1024 * 1024;

static json_object* read_config_json(int fd, const std::string& path) {
    json_tokener* tok = json_tokener_new();
    if (!tok) {
        config_warn("cannot parse '" + path + "'; using defaults");
        return nullptr;
    }
    json_tokener_set_flags(tok, JSON_TOKENER_STRICT);

    json_object* root = nullptr;
    json_tokener_error status = json_tokener_continue;
    size_t total = 0;
    char chunk[4096];
    std::string error;
    for (;;) {
        const ssize_t count = read(fd, chunk, std::min(sizeof(chunk), kMaxConfigBytes + 1 - total));
        if (count < 0 && errno == EINTR)
            continue;
        if (count <= 0) {
            if (count < 0)
                error = "cannot read '" + path + "'";
            break;
        }
        total += static_cast<size_t>(count);
        if (total > kMaxConfigBytes) {
            error = "config file is larger than 1 MiB";
            break;
        }

        // After the root is parsed, the rest of the file must be whitespace.
        size_t end = 0;
        if (status == json_tokener_continue) {
            root = json_tokener_parse_ex(tok, chunk, static_cast<int>(count));
            status = json_tokener_get_error(tok);
            if (status == json_tokener_continue)
                continue;
            if (status != json_tokener_success)
                break;
            end = json_tokener_get_parse_end(tok);
        }
        if (!only_json_whitespace(chunk, end, static_cast<size_t>(count))) {
            error = "unexpected data after the config object in '" + path + "'";
            break;
        }
    }
    json_tokener_free(tok);

    if (error.empty() && root && status == json_tokener_success)
        return root;
    if (root)
        json_object_put(root);
    if (error.empty())
        error = "cannot parse '" + path + "'";
    config_warn(error + "; using defaults");
    return nullptr;
}

static Config load_config() {
    Config cfg;
    const std::string path = config_path();
    const int fd = open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NONBLOCK);
    if (fd < 0) {
        if (errno != ENOENT)
            config_warn("cannot open '" + path + "'; using defaults");
        return cfg;
    }

    struct stat st{};
    if (fstat(fd, &st) < 0 || !S_ISREG(st.st_mode)) {
        close(fd);
        config_warn("config '" + path + "' must be a regular file; using defaults");
        return cfg;
    }
    if (st.st_size > static_cast<off_t>(kMaxConfigBytes)) {
        close(fd);
        config_warn("config file is larger than 1 MiB; using defaults");
        return cfg;
    }

    json_object* root = read_config_json(fd, path);
    close(fd);
    if (!root)
        return cfg;
    if (!json_object_is_type(root, json_type_object)) {
        config_warn("top-level value in '" + path + "' must be an object; using defaults");
        json_object_put(root);
        return cfg;
    }

    // Older files may still contain "v"; it is accepted but has no effect and
    // is no longer written. The socket protocol version is separate.
    warn_unknown_config_keys(root, "", {"v", "enabled", "temperature", "gamma", "schedule"});
    cfg.enabled = config_bool_value(root, "enabled", "", cfg.enabled);
    cfg.temperature = config_int_value(root, "temperature", "", cfg.temperature, kMinKelvin, kMaxKelvin);
    cfg.gamma = config_int_value(root, "gamma", "", cfg.gamma, kMinGamma, kMaxGamma);

    json_object* schedule = nullptr;
    if (json_object_object_get_ex(root, "schedule", &schedule)) {
        if (!json_object_is_type(schedule, json_type_object)) {
            config_warn("key 'schedule' must be an object; ignoring");
        } else {
            json_object* schedule_value = nullptr;
            cfg.schedule_present =
                json_object_object_get_ex(schedule, "enabled", &schedule_value) ||
                json_object_object_get_ex(schedule, "profiles", &schedule_value) ||
                json_object_object_get_ex(schedule, "day_start", &schedule_value) ||
                json_object_object_get_ex(schedule, "night_start", &schedule_value) ||
                json_object_object_get_ex(schedule, "day", &schedule_value) ||
                json_object_object_get_ex(schedule, "night", &schedule_value);
            warn_unknown_config_keys(schedule, "schedule",
                                     {"enabled", "profiles", "day_start", "night_start", "day", "night"});
            cfg.schedule.enabled = config_bool_value(schedule, "enabled", "schedule", cfg.schedule.enabled);

            json_object* profiles = nullptr;
            if (json_object_object_get_ex(schedule, "profiles", &profiles)) {
                if (!json_object_is_type(profiles, json_type_array)) {
                    config_warn("key 'schedule.profiles' must be an array; ignoring");
                } else {
                    std::vector<Profile> parsed;
                    bool ok = true;
                    const size_t count = json_object_array_length(profiles);
                    if (count > static_cast<size_t>(kMaxProfiles)) {
                        config_warn("schedule.profiles has more than 64 profiles; ignoring schedule");
                        cfg.schedule_error = "at most 64 profiles are allowed";
                        ok = false;
                    }
                    if (ok)
                        parsed.reserve(count);
                    for (size_t i = 0; ok && i < count; i++) {
                        Profile profile;
                        std::string perr;
                        const std::string base = "schedule.profiles[" + std::to_string(i) + "]";
                        if (!profile_from_json(json_object_array_get_idx(profiles, i), profile, perr, base)) {
                            config_warn(perr + "; ignoring profile and disabling schedule");
                            cfg.schedule_error = perr;
                            ok = false;
                            break;
                        }
                        parsed.push_back(std::move(profile));
                    }
                    if (ok)
                        cfg.schedule.profiles = std::move(parsed);
                }
            } else {
                auto legacy_time = [&](const char* key, int& target) {
                    json_object* value = nullptr;
                    if (!json_object_object_get_ex(schedule, key, &value))
                        return false;
                    if (!json_object_is_type(value, json_type_string)) {
                        config_warn("key '" + config_field_path("schedule", key) +
                                    "' must be a HH:MM string; ignoring");
                        return false;
                    }
                    int parsed = 0;
                    if (!parse_hhmm(json_object_get_string(value), parsed)) {
                        config_warn("key '" + config_field_path("schedule", key) +
                                    "' must be a valid HH:MM time; ignoring");
                        return false;
                    }
                    target = parsed;
                    return true;
                };

                int day_start = 7 * 60;
                int night_start = 19 * 60;
                bool legacy = legacy_time("day_start", day_start);
                legacy = legacy_time("night_start", night_start) || legacy;

                json_object* legacy_day = nullptr;
                json_object* legacy_night = nullptr;
                const bool has_legacy_day = json_object_object_get_ex(schedule, "day", &legacy_day);
                const bool has_legacy_night = json_object_object_get_ex(schedule, "night", &legacy_night);
                if (has_legacy_day) {
                    if (!json_object_is_type(legacy_day, json_type_object))
                        config_warn("key 'schedule.day' must be an object; ignoring");
                    else
                        warn_unknown_config_keys(legacy_day, "schedule.day", {"temperature", "gamma"});
                }
                if (has_legacy_night) {
                    if (!json_object_is_type(legacy_night, json_type_object))
                        config_warn("key 'schedule.night' must be an object; ignoring");
                    else
                        warn_unknown_config_keys(legacy_night, "schedule.night", {"temperature", "gamma"});
                }
                if (legacy || (has_legacy_day && json_object_is_type(legacy_day, json_type_object)) ||
                    (has_legacy_night && json_object_is_type(legacy_night, json_type_object))) {
                    Profile day{"day", day_start, night_start, kDefaultDayKelvin, kDefaultGamma};
                    Profile night{"night", night_start, day_start, kDefaultNightKelvin, kDefaultGamma};
                    read_profile_numbers(legacy_day, day, "schedule.day");
                    read_profile_numbers(legacy_night, night, "schedule.night");
                    cfg.schedule.profiles = {day, night};
                }
            }
        }
    }
    json_object_put(root);

    if (cfg.schedule_error.empty()) {
        std::string verr;
        if (!validate_profiles(cfg.schedule.profiles, verr)) {
            cfg.schedule_error = verr;
            config_warn(verr + "; schedule disabled until fixed");
        }
    }
    return cfg;
}

static json_object* profile_json(const Profile& profile) {
    json_object* obj = json_object_new_object();
    json_add(obj, "name", json_object_new_string(profile.name.c_str()));
    json_add(obj, "start", json_object_new_string(format_hhmm(profile.start).c_str()));
    json_add(obj, "end", json_object_new_string(format_hhmm(profile.end).c_str()));
    json_add(obj, "temperature", json_object_new_int(profile.temperature));
    json_add(obj, "gamma", json_object_new_int(profile.gamma));
    return obj;
}

static json_object* profiles_json(const std::vector<Profile>& profiles) {
    json_object* array = json_object_new_array();
    for (const Profile& profile : profiles)
        json_object_array_add(array, profile_json(profile));
    return array;
}

static json_object* schedule_config_json(const Config& cfg) {
    json_object* obj = json_object_new_object();
    json_add(obj, "enabled", json_object_new_boolean(cfg.schedule.enabled));
    json_add(obj, "profiles", profiles_json(cfg.schedule.profiles));
    return obj;
}

static json_object* schedule_status_json(const Config& cfg, const std::string& active) {
    json_object* obj = schedule_config_json(cfg);
    json_add(obj, "active", json_object_new_string(active.empty() ? "manual" : active.c_str()));
    if (!cfg.schedule_error.empty())
        json_add(obj, "error", json_object_new_string(cfg.schedule_error.c_str()));
    return obj;
}

class FileLock {
public:
    FileLock() = default;
    FileLock(const FileLock&) = delete;
    FileLock& operator=(const FileLock&) = delete;

    ~FileLock() {
        if (fd_ >= 0)
            close(fd_);
    }

    bool acquire(const std::string& path, int flags, std::string& err, bool* busy = nullptr) {
        fd_ = open(path.c_str(), O_WRONLY | O_CREAT | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK, 0600);
        if (fd_ >= 0) {
            int rc;
            do {
                rc = flock(fd_, LOCK_EX | flags);
            } while (rc < 0 && errno == EINTR);
            if (rc == 0)
                return true;
            if (busy)
                *busy = errno == EWOULDBLOCK;
        }
        err = "cannot lock " + path + ": " + std::strerror(errno);
        return false;
    }

private:
    int fd_ = -1;
};

static bool lock_config(FileLock& lock, std::string& err) {
    const std::string dir = config_dir_path();
    if (!mkdir_p(dir, 0755)) {
        err = "cannot create " + dir + ": " + std::strerror(errno);
        return false;
    }
    return lock.acquire(dir + "/config.lock", 0, err);
}

static bool save_config(const Config& cfg, std::string& err) {
    const std::string dir = config_dir_path();
    if (!mkdir_p(dir, 0755)) {
        err = "cannot create " + dir + ": " + std::strerror(errno);
        return false;
    }

    json_object* root = json_object_new_object();
    if (!root) {
        err = "out of memory";
        return false;
    }
    json_add(root, "enabled", json_object_new_boolean(cfg.enabled));
    json_add(root, "temperature", json_object_new_int(cfg.temperature));
    json_add(root, "gamma", json_object_new_int(cfg.gamma));
    if (cfg.schedule_present)
        json_add(root, "schedule", schedule_config_json(cfg));
    const char* text = json_object_to_json_string_ext(root, kConfigJsonFlags);
    if (!text) {
        json_object_put(root);
        err = "cannot serialize configuration";
        return false;
    }
    std::string body = text;
    if (!body.empty() && body.back() != '\n')
        body.push_back('\n');
    json_object_put(root);

    const std::string path = config_path();
    const std::string tmp = path + ".tmp." + std::to_string(static_cast<long long>(getpid()));
    int fd = open(tmp.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    if (fd < 0) {
        err = "cannot create " + tmp + ": " + std::strerror(errno);
        return false;
    }

    bool ok = true;
    size_t off = 0;
    while (off < body.size()) {
        ssize_t n = write(fd, body.data() + off, body.size() - off);
        if (n < 0) {
            if (errno == EINTR)
                continue;
            ok = false;
            break;
        }
        if (n == 0) {
            ok = false;
            break;
        }
        off += static_cast<size_t>(n);
    }
    int saved_errno = errno;
    if (ok && fsync(fd) < 0) {
        ok = false;
        saved_errno = errno;
    }
    if (close(fd) < 0 && ok) {
        ok = false;
        saved_errno = errno;
    }
    if (!ok) {
        unlink(tmp.c_str());
        err = "cannot write " + path + ": " + std::strerror(saved_errno ? saved_errno : EIO);
        return false;
    }
    if (rename(tmp.c_str(), path.c_str()) < 0) {
        saved_errno = errno;
        unlink(tmp.c_str());
        err = "cannot replace " + path + ": " + std::strerror(saved_errno);
        return false;
    }
    return true;
}

static void write_startup_error(const std::string& message) {
    const std::string dir = runtime_dir();
    if (!mkdir_p(dir, 0700))
        return;
    int fd = open(startup_error_path().c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
    if (fd < 0)
        return;
    const std::string line = message + "\n";
    ssize_t ignored = write(fd, line.c_str(), line.size());
    (void)ignored;
    close(fd);
}

static void clear_startup_error() {
    unlink(startup_error_path().c_str());
}

static std::string read_startup_error() {
    const std::string path = startup_error_path();
    int fd = open(path.c_str(), O_RDONLY | O_CLOEXEC);
    if (fd < 0)
        return "";
    char buf[512];
    ssize_t n = read(fd, buf, sizeof(buf) - 1);
    close(fd);
    if (n <= 0)
        return "";
    buf[n] = '\0';
    std::string out(buf);
    while (!out.empty() && (out.back() == '\n' || out.back() == '\r'))
        out.pop_back();
    return out;
}

// ---- scheduled profile behavior -------------------------------------------

static int local_minutes(std::time_t now = std::time(nullptr)) {
    struct tm local{};
    if (!localtime_r(&now, &local))
        return 0;
    return local.tm_hour * 60 + local.tm_min;
}

static bool profile_contains(const Profile& profile, int now) {
    if (profile.start < profile.end)
        return now >= profile.start && now < profile.end;
    return now >= profile.start || now < profile.end;
}

static Profile active_profile(const Config& cfg, std::string* active_name = nullptr,
                              std::time_t when = std::time(nullptr)) {
    if (active_name)
        active_name->clear();
    const Profile manual{"", 0, 0, cfg.temperature, cfg.gamma};
    if (!cfg.schedule.enabled || !cfg.schedule_error.empty())
        return manual;

    const int now = local_minutes(when);
    const Profile* found = nullptr;
    for (const Profile& profile : cfg.schedule.profiles) {
        if (!profile_contains(profile, now))
            continue;
        if (found)
            return manual;
        found = &profile;
    }
    if (!found)
        return manual;
    if (active_name)
        *active_name = found->name;
    return *found;
}

static Profile* find_active_profile(Config& cfg) {
    if (!cfg.schedule.enabled || !cfg.schedule_error.empty())
        return nullptr;
    const int now = local_minutes();
    Profile* found = nullptr;
    for (Profile& profile : cfg.schedule.profiles) {
        if (!profile_contains(profile, now))
            continue;
        if (found)
            return nullptr;
        found = &profile;
    }
    return found;
}

static void set_active_temperature(Config& cfg, int temperature) {
    if (Profile* profile = find_active_profile(cfg))
        profile->temperature = temperature;
    else
        cfg.temperature = temperature;
}

static void adjust_active_temperature(Config& cfg, int delta) {
    Profile* profile = find_active_profile(cfg);
    int& temperature = profile ? profile->temperature : cfg.temperature;
    temperature = std::clamp(temperature + delta, kMinKelvin, kMaxKelvin);
}

static void set_active_gamma(Config& cfg, int gamma) {
    if (Profile* profile = find_active_profile(cfg))
        profile->gamma = gamma;
    else
        cfg.gamma = gamma;
}

// ---- daemon ----------------------------------------------------------------

struct Output {
    uint32_t global = 0;
    wl_output* proxy = nullptr;
};

struct Daemon {
    wl_display* display = nullptr;
    wl_registry* registry = nullptr;
    wl_proxy* ctm = nullptr;
    uint32_t ctm_version = 1;
    bool blocked = false;
    bool ready = false;
    std::vector<Output> outputs;

    Config cfg;
    int temperature = kDefaultKelvin;
    int gamma = kDefaultGamma;
    std::string active_profile_name;

    Matrix current = identity_matrix();
    Matrix target = identity_matrix();
    bool fading = false;
    bool needs_flush = false;
    Matrix fade_from{};
    Matrix fade_to{};
    int64_t fade_start = 0;
    int64_t next_frame = 0;
    bool schedule_dirty = true;

    int listen_fd = -1;
    std::vector<int> subscribers;
    bool quit = false;
    int exit_code = 0;
};

static bool send_json(int fd, json_object* obj);
static void send_error(int fd, const char* code, const char* message);
static void broadcast_state(Daemon& d);

static json_object* make_status_data(const Config& cfg, const Profile& profile, const std::string& active,
                                     bool daemon, bool blocked, int outputs, bool fading, int pid) {
    json_object* o = json_object_new_object();
    json_add(o, "enabled", json_object_new_boolean(cfg.enabled));
    json_add(o, "temperature", json_object_new_int(profile.temperature));
    json_add(o, "gamma", json_object_new_int(profile.gamma));
    json_add(o, "daemon", json_object_new_boolean(daemon));
    json_add(o, "blocked", json_object_new_boolean(blocked));
    json_add(o, "outputs", json_object_new_int(outputs));
    json_add(o, "fading", json_object_new_boolean(fading));
    json_add(o, "pid", json_object_new_int(pid));
    json_add(o, "min", json_object_new_int(kMinKelvin));
    json_add(o, "max", json_object_new_int(kMaxKelvin));
    json_add(o, "step", json_object_new_int(kStep));
    json_add(o, "schedule", schedule_status_json(cfg, active));
    return o;
}

static json_object* daemon_status(const Daemon& d) {
    return make_status_data(d.cfg, Profile{"", 0, 0, d.temperature, d.gamma}, d.active_profile_name,
                            true, d.blocked, static_cast<int>(d.outputs.size()),
                            d.fading, static_cast<int>(getpid()));
}

static json_object* frame_ok(json_object* data) {
    json_object* o = json_object_new_object();
    json_add(o, "v", json_object_new_int(kProtocolVersion));
    json_add(o, "ok", json_object_new_boolean(1));
    json_add(o, "data", data ? data : json_object_new_object());
    json_add(o, "format", json_object_new_string(kFormat));
    return o;
}

static json_object* frame_error(const std::string& code, const std::string& message) {
    json_object* err = json_object_new_object();
    json_add(err, "code", json_object_new_string(code.c_str()));
    json_add(err, "message", json_object_new_string(message.c_str()));
    json_object* o = json_object_new_object();
    json_add(o, "v", json_object_new_int(kProtocolVersion));
    json_add(o, "ok", json_object_new_boolean(0));
    json_add(o, "error", err);
    json_add(o, "format", json_object_new_string(kFormat));
    return o;
}

static void print_json(json_object* obj, FILE* stream) {
    const char* text = json_object_to_json_string_ext(obj, kJsonFlags);
    if (text) {
        std::fputs(text, stream);
        std::fputc('\n', stream);
    }
    json_object_put(obj);
}

static bool send_all(int fd, const char* text, size_t len, int flags) {
    ssize_t n;
    do {
        n = send(fd, text, len, flags | MSG_NOSIGNAL);
    } while (n < 0 && errno == EINTR);
    return n == static_cast<ssize_t>(len);
}

static bool send_json(int fd, json_object* obj) {
    const char* text = json_object_to_json_string_ext(obj, kJsonFlags);
    const bool sent = text && send_all(fd, text, std::strlen(text), 0);
    json_object_put(obj);
    return sent;
}

static void send_error(int fd, const char* code, const char* message) {
    send_json(fd, frame_error(code, message));
}

static void broadcast_state(Daemon& d) {
    if (d.subscribers.empty())
        return;

    json_object* root = json_object_new_object();
    json_add(root, "v", json_object_new_int(kProtocolVersion));
    json_add(root, "event", json_object_new_string("state"));
    json_add(root, "data", daemon_status(d));
    json_add(root, "format", json_object_new_string(kFormat));

    const char* text = json_object_to_json_string_ext(root, kJsonFlags);
    if (text) {
        const size_t len = std::strlen(text);
        for (size_t i = 0; i < d.subscribers.size();) {
            if (send_all(d.subscribers[i], text, len, MSG_DONTWAIT)) {
                i++;
            } else {
                close(d.subscribers[i]);
                d.subscribers.erase(d.subscribers.begin() + static_cast<std::ptrdiff_t>(i));
            }
        }
    }
    json_object_put(root);
}

struct CtmListener {
    void (*blocked)(void*, void*);
};

static void ctm_blocked(void* data, void*) {
    Daemon* d = static_cast<Daemon*>(data);
    if (!d->blocked)
        daemon_log("CTM blocked: another manager took ownership");
    d->blocked = true;
}

static CtmListener ctm_listener = {ctm_blocked};

static void output_geometry(void*, wl_output*, int32_t, int32_t, int32_t, int32_t, int32_t, const char*, const char*, int32_t) {}
static void output_mode(void*, wl_output*, uint32_t, int32_t, int32_t, int32_t) {}
static void output_done(void*, wl_output*) {}
static void output_scale(void*, wl_output*, int32_t) {}

static const wl_output_listener output_listener = {
    output_geometry, output_mode, output_done, output_scale, nullptr, nullptr,
};

static bool apply_matrix(Daemon& d, const Matrix& m, wl_output* only = nullptr);

static void registry_global(void* data, wl_registry* registry, uint32_t name, const char* interface, uint32_t version) {
    Daemon* d = static_cast<Daemon*>(data);
    if (std::strcmp(interface, "hyprland_ctm_control_manager_v1") == 0) {
        if (d->ctm)
            return;
        uint32_t target_version = std::min<uint32_t>(version, 2);
        if (target_version < 1)
            target_version = 1;
        d->ctm = static_cast<wl_proxy*>(wl_registry_bind(registry, name, &hyprland_ctm_control_manager_v1_interface, target_version));
        d->ctm_version = target_version;
        if (d->ctm && target_version >= 2)
            wl_proxy_add_listener(d->ctm, reinterpret_cast<void (**)(void)>(&ctm_listener), d);
        return;
    }
    if (std::strcmp(interface, "wl_output") == 0) {
        uint32_t target_version = std::min<uint32_t>(version, 3);
        if (target_version < 1)
            target_version = 1;
        wl_output* out = static_cast<wl_output*>(wl_registry_bind(registry, name, &wl_output_interface, target_version));
        if (!out)
            return;
        wl_output_add_listener(out, &output_listener, d);
        d->outputs.push_back({name, out});
        if (d->ready && d->ctm && !d->blocked)
            apply_matrix(*d, d->current, out);
    }
}

static void release_output(wl_output* output) {
    if (wl_output_get_version(output) >= WL_OUTPUT_RELEASE_SINCE_VERSION)
        wl_output_release(output);
    else
        wl_output_destroy(output);
}

static void registry_global_remove(void* data, wl_registry*, uint32_t name) {
    Daemon* d = static_cast<Daemon*>(data);
    for (auto it = d->outputs.begin(); it != d->outputs.end(); ++it) {
        if (it->global == name) {
            release_output(it->proxy);
            d->outputs.erase(it);
            return;
        }
    }
}

static const wl_registry_listener registry_listener = {
    registry_global, registry_global_remove,
};

static bool wayland_init(Daemon& d, std::string& err) {
    d.display = wl_display_connect(nullptr);
    if (!d.display) {
        err = "cannot connect to a Wayland display";
        return false;
    }
    d.registry = wl_display_get_registry(d.display);
    if (!d.registry) {
        err = "cannot get the Wayland registry";
        return false;
    }
    if (wl_registry_add_listener(d.registry, &registry_listener, &d) < 0) {
        err = "cannot listen to the Wayland registry";
        return false;
    }
    if (wl_display_roundtrip(d.display) < 0) {
        err = "Wayland connection failed";
        return false;
    }
    if (!d.ctm) {
        err = "the compositor does not support hyprland-ctm-control-v1";
        return false;
    }
    if (wl_display_roundtrip(d.display) < 0) {
        err = "Wayland connection failed";
        return false;
    }
    if (d.blocked) {
        err = "another CTM manager is active";
        return false;
    }
    d.ready = true;
    return true;
}

static void wayland_teardown(Daemon& d, bool restore_identity) {
    if (!d.display)
        return;
    if (restore_identity && d.ctm && !d.blocked)
        apply_matrix(d, identity_matrix());
    for (const Output& o : d.outputs)
        release_output(o.proxy);
    d.outputs.clear();
    if (d.registry) {
        wl_registry_destroy(d.registry);
        d.registry = nullptr;
    }
    if (d.ctm) {
        wl_proxy_marshal_flags(d.ctm, 2, nullptr, d.ctm_version, WL_MARSHAL_FLAG_DESTROY);
        d.ctm = nullptr;
    }
    wl_display_flush(d.display);
    wl_display_disconnect(d.display);
    d.display = nullptr;
}

static bool flush_wayland(Daemon& d) {
    const int result = wl_display_flush(d.display);
    d.needs_flush = result < 0 && errno == EAGAIN;
    return result >= 0 || d.needs_flush;
}

static bool apply_matrix(Daemon& d, const Matrix& m, wl_output* only) {
    if (!d.ctm || d.blocked)
        return false;
    if (d.outputs.empty())
        return true;

    wl_fixed_t values[9];
    for (size_t i = 0; i < 9; i++)
        values[i] = wl_fixed_from_double(m.m[i]);
    for (const Output& o : d.outputs) {
        if (only && o.proxy != only)
            continue;
        wl_proxy_marshal_flags(d.ctm, 0, nullptr, d.ctm_version, 0, o.proxy,
                               values[0], values[1], values[2], values[3], values[4],
                               values[5], values[6], values[7], values[8]);
    }
    wl_proxy_marshal_flags(d.ctm, 1, nullptr, d.ctm_version, 0);
    return flush_wayland(d);
}

static int64_t monotonic_ms() {
    struct timespec ts{};
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<int64_t>(ts.tv_sec) * 1000 + ts.tv_nsec / 1000000;
}

static void begin_fade(Daemon& d, const Matrix& to) {
    if (d.fading && matrix_equal(d.target, to))
        return;
    d.target = to;
    if (matrix_equal(d.current, to)) {
        d.fading = false;
        return;
    }
    d.fade_from = d.current;
    d.fade_to = to;
    d.fade_start = monotonic_ms();
    d.next_frame = d.fade_start + kFrameMs;
    d.fading = true;
}

static void fade_tick(Daemon& d, int64_t now) {
    if (!d.fading || now < d.next_frame)
        return;
    d.next_frame = std::min(now + kFrameMs, d.fade_start + kFadeMs);
    double t = static_cast<double>(now - d.fade_start) / kFadeMs;
    if (t >= 1.0) {
        d.current = d.fade_to;
        d.fading = false;
        apply_matrix(d, d.current);
        return;
    }
    if (t < 0.0)
        t = 0.0;
    const double e = t * t * (3.0 - 2.0 * t);
    for (int i = 0; i < 9; i++)
        d.current.m[i] = d.fade_from.m[i] + (d.fade_to.m[i] - d.fade_from.m[i]) * e;
    apply_matrix(d, d.current);
}

static void apply_current(Daemon& d, bool force = false) {
    d.schedule_dirty = true;
    std::string active;
    const Profile profile = active_profile(d.cfg, &active);
    d.temperature = profile.temperature;
    d.gamma = profile.gamma;
    d.active_profile_name = active;

    daemon_log("state: enabled=" + std::string(d.cfg.enabled ? "on" : "off") +
               ", profile=" + (active.empty() ? "manual" : active) +
               ", temperature=" + std::to_string(d.temperature) + "K" +
               ", gamma=" + std::to_string(d.gamma) + "%" +
               ", schedule=" + std::string(d.cfg.schedule.enabled ? "on" : "off") +
               ", profiles=" + std::to_string(d.cfg.schedule.profiles.size()));

    const Matrix to = d.cfg.enabled ? kelvin_matrix(d.temperature, d.gamma) : identity_matrix();
    begin_fade(d, to);
    if (force && !d.fading)
        apply_matrix(d, d.current);
}

static void schedule_tick(Daemon& d, std::time_t now) {
    std::string active;
    const Profile profile = active_profile(d.cfg, &active, now);
    if (d.active_profile_name == active)
        return;

    d.active_profile_name = active;
    d.temperature = profile.temperature;
    d.gamma = profile.gamma;
    daemon_log("schedule: switched to " + (active.empty() ? std::string("manual") : "\"" + active + "\"") +
               ", temperature=" + std::to_string(d.temperature) + "K" +
               ", gamma=" + std::to_string(d.gamma) + "%");
    if (d.cfg.enabled)
        begin_fade(d, kelvin_matrix(d.temperature, d.gamma));
    broadcast_state(d);
}

static std::time_t next_schedule_boundary(const Schedule& schedule, std::time_t now) {
    struct tm local{};
    if (!localtime_r(&now, &local))
        return 0;

    constexpr int seconds_per_day = 24 * 60 * 60;
    const int seconds_since_midnight = (local.tm_hour * 60 + local.tm_min) * 60 + local.tm_sec;
    int delay = seconds_per_day;
    for (const Profile& profile : schedule.profiles) {
        for (int boundary : {profile.start, profile.end}) {
            const int delta = boundary * 60 - seconds_since_midnight;
            delay = std::min(delay, delta > 0 ? delta : delta + seconds_per_day);
        }
    }

    // Wake at an offset change before the next nominal boundary. The local
    // clock can skip over a profile boundary or return to an earlier profile.
    std::time_t next = now + delay;
    struct tm future{};
    if (localtime_r(&next, &future) && future.tm_gmtoff != local.tm_gmtoff) {
        std::time_t low = now;
        while (next - low > 1) {
            const std::time_t mid = low + (next - low) / 2;
            if (!localtime_r(&mid, &future))
                break;
            if (future.tm_gmtoff == local.tm_gmtoff)
                low = mid;
            else
                next = mid;
        }
    }
    return next;
}

static bool arm_schedule(Daemon& d, int fd) {
    int result;
    do {
        itimerspec timer{};
        if (d.cfg.schedule.enabled && d.cfg.schedule_error.empty() && !d.cfg.schedule.profiles.empty()) {
            const std::time_t now = std::time(nullptr);
            schedule_tick(d, now);
            timer.it_value.tv_sec = next_schedule_boundary(d.cfg.schedule, now);
        }
        result = timerfd_settime(fd, TFD_TIMER_ABSTIME | TFD_TIMER_CANCEL_ON_SET, &timer, nullptr);
    } while (result < 0 && errno == ECANCELED);
    if (result < 0) {
        daemon_log(std::string("cannot set schedule timer: ") + std::strerror(errno));
        return false;
    }
    d.schedule_dirty = false;
    return true;
}

static bool commit_and_reply(Daemon& d, int fd, Config&& next, std::string& err) {
    if (!save_config(next, err)) {
        send_error(fd, "io", err.c_str());
        return false;
    }
    d.cfg = std::move(next);
    apply_current(d);
    send_json(fd, frame_ok(daemon_status(d)));
    broadcast_state(d);
    return true;
}

static bool request_int(json_object* req, const char* key, int& out) {
    json_object* v = nullptr;
    if (!json_object_object_get_ex(req, key, &v) || !json_object_is_type(v, json_type_int))
        return false;
    out = json_object_get_int(v);
    return true;
}

static bool profile_name_from_request(json_object* req, std::string& name, std::string& err) {
    if (!json_string_value(req, "name", name) || name.empty()) {
        err = "profile name is required";
        return false;
    }
    if (name.size() > 64) {
        err = "profile name must be 64 characters or fewer";
        return false;
    }
    if (has_control_chars(name)) {
        err = "profile name must not contain control characters";
        return false;
    }
    return true;
}

static bool profile_time_from_request(json_object* req, const char* key, int& minutes, std::string& err) {
    std::string text;
    if (!json_string_value(req, key, text)) {
        err = std::string(key) + " is required (HH:MM)";
        return false;
    }
    if (!parse_hhmm(text, minutes)) {
        err = std::string(key) + " must be a valid HH:MM time";
        return false;
    }
    return true;
}

static bool profile_optional_time_from_request(json_object* req, const char* key, int& minutes, std::string& err) {
    json_object* value = nullptr;
    if (!json_object_object_get_ex(req, key, &value))
        return true;
    if (!json_object_is_type(value, json_type_string)) {
        err = std::string(key) + " must be a HH:MM string";
        return false;
    }
    int parsed = 0;
    if (!parse_hhmm(json_object_get_string(value), parsed)) {
        err = std::string(key) + " must be a valid HH:MM time";
        return false;
    }
    minutes = parsed;
    return true;
}

static bool profile_number_from_request(json_object* req, const char* key, int low, int high,
                                        int& out, bool required, std::string& err) {
    json_object* value = nullptr;
    if (!json_object_object_get_ex(req, key, &value)) {
        if (required) {
            err = std::string(key) + " is required";
            return false;
        }
        return true;
    }
    if (!json_object_is_type(value, json_type_int)) {
        err = std::string(key) + " must be an integer";
        return false;
    }
    out = json_object_get_int(value);
    if (out < low || out > high) {
        if (std::strcmp(key, "temperature") == 0)
            err = "temperature must be between 1000 and 20000 K";
        else
            err = "gamma must be between 0 and 200";
        return false;
    }
    return true;
}

static bool profile_add_from_request(json_object* req, Profile& profile, std::string& err) {
    if (!profile_name_from_request(req, profile.name, err))
        return false;
    if (!profile_time_from_request(req, "start", profile.start, err) ||
        !profile_time_from_request(req, "end", profile.end, err))
        return false;
    if (profile.start == profile.end) {
        err = "profile '" + profile.name + "' must have different start and end times";
        return false;
    }
    profile.temperature = kDefaultKelvin;
    profile.gamma = kDefaultGamma;
    if (!profile_number_from_request(req, "temperature", kMinKelvin, kMaxKelvin, profile.temperature, true, err) ||
        !profile_number_from_request(req, "gamma", kMinGamma, kMaxGamma, profile.gamma, false, err))
        return false;
    return true;
}

static void handle_profile(Daemon& d, int fd, json_object* req) {
    std::string action;
    if (!json_string_value(req, "action", action)) {
        send_error(fd, "invalid-argument", "profile.action is required (add, set, remove or list)");
        return;
    }
    if (action == "list") {
        std::string active;
        active_profile(d.cfg, &active);
        send_json(fd, frame_ok(schedule_status_json(d.cfg, active)));
        return;
    }

    Config next = load_config();
    if (action == "add") {
        Profile profile;
        std::string err;
        if (!profile_add_from_request(req, profile, err)) {
            send_error(fd, "invalid-argument", err.c_str());
            return;
        }
        for (const Profile& existing : next.schedule.profiles) {
            if (existing.name == profile.name) {
                const std::string message = "profile '" + profile.name + "' already exists";
                send_error(fd, "invalid-argument", message.c_str());
                return;
            }
        }
        next.schedule.profiles.push_back(profile);
    } else if (action == "set") {
        std::string name;
        std::string err;
        if (!profile_name_from_request(req, name, err)) {
            send_error(fd, "invalid-argument", err.c_str());
            return;
        }
        Profile* target = nullptr;
        for (Profile& profile : next.schedule.profiles) {
            if (profile.name == name) {
                target = &profile;
                break;
            }
        }
        if (!target) {
            const std::string message = "unknown profile '" + name + "'";
            send_error(fd, "invalid-argument", message.c_str());
            return;
        }
        if (!profile_optional_time_from_request(req, "start", target->start, err) ||
            !profile_optional_time_from_request(req, "end", target->end, err) ||
            !profile_number_from_request(req, "temperature", kMinKelvin, kMaxKelvin, target->temperature, false, err) ||
            !profile_number_from_request(req, "gamma", kMinGamma, kMaxGamma, target->gamma, false, err)) {
            send_error(fd, "invalid-argument", err.c_str());
            return;
        }
        if (target->start == target->end) {
            send_error(fd, "invalid-argument", "profile start and end must differ");
            return;
        }
    } else if (action == "remove") {
        std::string name;
        std::string err;
        if (!profile_name_from_request(req, name, err)) {
            send_error(fd, "invalid-argument", err.c_str());
            return;
        }
        auto it = std::find_if(next.schedule.profiles.begin(), next.schedule.profiles.end(),
                               [&](const Profile& profile) { return profile.name == name; });
        if (it == next.schedule.profiles.end()) {
            const std::string message = "unknown profile '" + name + "'";
            send_error(fd, "invalid-argument", message.c_str());
            return;
        }
        next.schedule.profiles.erase(it);
    } else {
        send_error(fd, "invalid-argument", "profile.action must be add, set, remove or list");
        return;
    }

    std::string err;
    if (!validate_profiles(next.schedule.profiles, err)) {
        send_error(fd, "invalid-argument", err.c_str());
        return;
    }
    next.schedule_present = true;
    next.schedule_error.clear();
    commit_and_reply(d, fd, std::move(next), err);
}

static bool peer_is_self(int fd) {
    struct ucred cred{};
    socklen_t len = sizeof(cred);
    if (getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &cred, &len) < 0)
        return false;
    return cred.uid == geteuid();
}

static bool handle_client(Daemon& d, int fd) {
    char buf[4096];
    ssize_t n;
    do {
        n = recv(fd, buf, sizeof(buf) - 1, MSG_TRUNC);
    } while (n < 0 && errno == EINTR);
    if (n > static_cast<ssize_t>(sizeof(buf) - 1)) {
        send_error(fd, "protocol", "request is too large");
        return false;
    }
    if (n <= 0)
        return false;
    buf[n] = '\0';

    json_tokener* tok = json_tokener_new();
    if (!tok) {
        send_error(fd, "protocol", "out of memory");
        return false;
    }
    json_tokener_set_flags(tok, JSON_TOKENER_STRICT);
    json_object* req = json_tokener_parse_ex(tok, buf, static_cast<int>(n));
    enum json_tokener_error jerr = json_tokener_get_error(tok);
    const size_t parse_end = json_tokener_get_parse_end(tok);
    json_tokener_free(tok);
    if (!req || jerr != json_tokener_success ||
        !only_json_whitespace(buf, parse_end, static_cast<size_t>(n))) {
        if (req)
            json_object_put(req);
        send_error(fd, "protocol", "invalid JSON request");
        return false;
    }
    if (!json_object_is_type(req, json_type_object)) {
        json_object_put(req);
        send_error(fd, "protocol", "request must be a JSON object");
        return false;
    }

    json_object* version = nullptr;
    if (json_object_object_get_ex(req, "v", &version) &&
        (!json_object_is_type(version, json_type_int) || json_object_get_int64(version) != kProtocolVersion)) {
        json_object_put(req);
        send_error(fd, "protocol", "unsupported protocol version");
        return false;
    }

    json_object* cmd_obj = nullptr;
    if (!json_object_object_get_ex(req, "cmd", &cmd_obj) || !json_object_is_type(cmd_obj, json_type_string)) {
        json_object_put(req);
        send_error(fd, "protocol", "missing command");
        return false;
    }
    const std::string cmd(json_object_get_string(cmd_obj),
                          static_cast<size_t>(json_object_get_string_len(cmd_obj)));
    FileLock config_lock;
    std::string action;
    const bool mutates = cmd == "set" || cmd == "on" || cmd == "off" || cmd == "toggle" ||
                         cmd == "inc" || cmd == "dec" || cmd == "gamma" || cmd == "schedule" ||
                         (cmd == "profile" && json_string_value(req, "action", action) &&
                          (action == "add" || action == "set" || action == "remove"));
    std::string lock_error;
    if (mutates && !lock_config(config_lock, lock_error)) {
        json_object_put(req);
        send_error(fd, "io", lock_error.c_str());
        return false;
    }
    bool keep_open = false;

    if (cmd == "ping") {
        json_object* data = json_object_new_object();
        json_add(data, "pong", json_object_new_boolean(1));
        json_add(data, "version", json_object_new_string(kVersion));
        json_add(data, "protocol", json_object_new_int(kProtocolVersion));
        json_add(data, "pid", json_object_new_int(static_cast<int>(getpid())));
        send_json(fd, frame_ok(data));
    } else if (cmd == "status") {
        send_json(fd, frame_ok(daemon_status(d)));
    } else if (cmd == "subscribe") {
        if (d.subscribers.size() >= kMaxSubscribers) {
            send_error(fd, "unavailable", "too many subscribers");
        } else {
            json_object* data = json_object_new_object();
            json_add(data, "subscribed", json_object_new_boolean(1));
            keep_open = send_json(fd, frame_ok(data));
            if (keep_open)
                d.subscribers.push_back(fd);
        }
    } else if (cmd == "set") {
        json_object* enabled_obj = nullptr;
        int temperature = 0;
        int gamma = 0;
        const bool valid = json_object_object_get_ex(req, "enabled", &enabled_obj) &&
                           json_object_is_type(enabled_obj, json_type_boolean) &&
                           request_int(req, "temperature", temperature) &&
                           request_int(req, "gamma", gamma);
        if (!valid) {
            send_error(fd, "invalid-argument", "set requires enabled, temperature and gamma");
        } else if (temperature < kMinKelvin || temperature > kMaxKelvin) {
            send_error(fd, "invalid-argument", "temperature must be between 1000 and 20000 K");
        } else if (gamma < kMinGamma || gamma > kMaxGamma) {
            send_error(fd, "invalid-argument", "gamma must be between 0 and 200");
        } else {
            Config next = load_config();
            next.enabled = json_object_get_boolean(enabled_obj) != 0;
            if (next.schedule.enabled) {
                if (Profile* profile = find_active_profile(next)) {
                    profile->temperature = temperature;
                    profile->gamma = gamma;
                } else {
                    next.temperature = temperature;
                    next.gamma = gamma;
                }
            } else {
                next.temperature = temperature;
                next.gamma = gamma;
            }
            std::string err;
            commit_and_reply(d, fd, std::move(next), err);
        }
    } else if (cmd == "on" || cmd == "off" || cmd == "toggle") {
        Config next = load_config();
        if (cmd == "on")
            next.enabled = true;
        else if (cmd == "off")
            next.enabled = false;
        else
            next.enabled = !next.enabled;
        std::string err;
        commit_and_reply(d, fd, std::move(next), err);
    } else if (cmd == "inc" || cmd == "dec") {
        int step = kStep;
        json_object* step_obj = nullptr;
        bool step_ok = true;
        if (json_object_object_get_ex(req, "step", &step_obj)) {
            if (!json_object_is_type(step_obj, json_type_int)) {
                step_ok = false;
            } else {
                step = json_object_get_int(step_obj);
                step_ok = step >= 1 && step <= 10000;
            }
        }
        if (!step_ok) {
            send_error(fd, "invalid-argument", "step must be between 1 and 10000 K");
        } else {
            Config next = load_config();
            adjust_active_temperature(next, cmd == "inc" ? step : -step);
            std::string err;
            commit_and_reply(d, fd, std::move(next), err);
        }
    } else if (cmd == "gamma") {
        int gamma = 0;
        if (!request_int(req, "gamma", gamma)) {
            send_error(fd, "invalid-argument", "gamma requires a value");
        } else if (gamma < kMinGamma || gamma > kMaxGamma) {
            send_error(fd, "invalid-argument", "gamma must be between 0 and 200");
        } else {
            Config next = load_config();
            set_active_gamma(next, gamma);
            std::string err;
            commit_and_reply(d, fd, std::move(next), err);
        }
    } else if (cmd == "schedule") {
        json_object* enabled_obj = nullptr;
        if (!json_object_object_get_ex(req, "enabled", &enabled_obj) ||
            !json_object_is_type(enabled_obj, json_type_boolean)) {
            send_error(fd, "invalid-argument", "schedule requires enabled");
        } else {
            Config config = load_config();
            const bool enabled = json_object_get_boolean(enabled_obj) != 0;
            config.schedule_present = true;
            config.schedule.enabled = enabled;
            std::string err = config.schedule_error;
            if (enabled && err.empty()) {
                std::string verr;
                if (!validate_profiles(config.schedule.profiles, verr))
                    err = verr;
            }
            if (enabled && !err.empty()) {
                const std::string message = "cannot enable schedule: " + err;
                send_error(fd, "invalid-argument", message.c_str());
            } else {
                if (enabled)
                    config.schedule_error.clear();
                commit_and_reply(d, fd, std::move(config), err);
            }
        }
    } else if (cmd == "profile") {
        handle_profile(d, fd, req);
    } else if (cmd == "apply") {
        daemon_log("request: apply");
        apply_current(d, true);
        send_json(fd, frame_ok(daemon_status(d)));
        broadcast_state(d);
    } else if (cmd == "reload") {
        daemon_log("request: reload");
        d.cfg = load_config();
        apply_current(d, json_bool(req, "force", false));
        send_json(fd, frame_ok(daemon_status(d)));
        broadcast_state(d);
    } else if (cmd == "quit") {
        daemon_log("request: quit");
        d.current = identity_matrix();
        d.fading = false;
        if (d.ctm && !d.blocked)
            apply_matrix(d, d.current);
        json_object* data = json_object_new_object();
        json_add(data, "running", json_object_new_boolean(0));
        send_json(fd, frame_ok(data));
        d.quit = true;
    } else {
        send_error(fd, "protocol", "unknown command");
    }

    json_object_put(req);
    return keep_open;
}

static int try_connect(const std::string& path);

static bool create_listen_socket(const std::string& path, int& fd_out, std::string& err) {
    if (path.size() + 1 > sizeof(sockaddr_un::sun_path)) {
        err = "socket path is too long";
        return false;
    }
    int fd = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
    if (fd < 0) {
        err = std::string("cannot create socket: ") + std::strerror(errno);
        return false;
    }
    sockaddr_un addr{};
    addr.sun_family = AF_UNIX;
    std::memcpy(addr.sun_path, path.c_str(), path.size() + 1);

    if (bind(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) < 0) {
        int failure = errno;
        if (failure == EADDRINUSE) {
            const int existing = try_connect(path);
            if (existing >= 0) {
                close(existing);
                err = "another daemon is running";
                close(fd);
                return false;
            }
            struct stat entry{};
            if (errno == ECONNREFUSED && lstat(path.c_str(), &entry) == 0 &&
                S_ISSOCK(entry.st_mode) && unlink(path.c_str()) == 0) {
                if (bind(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == 0)
                    failure = 0;
                else
                    failure = errno;
            }
        }
        if (failure != 0) {
            err = std::string("cannot bind socket: ") + std::strerror(failure);
            close(fd);
            return false;
        }
    }
    if (chmod(path.c_str(), 0600) < 0) {
        err = std::string("cannot protect socket: ") + std::strerror(errno);
        close(fd);
        unlink(path.c_str());
        return false;
    }
    if (listen(fd, 16) < 0) {
        err = std::string("cannot listen on socket: ") + std::strerror(errno);
        close(fd);
        unlink(path.c_str());
        return false;
    }
    fd_out = fd;
    return true;
}

static volatile sig_atomic_t g_quit = 0;

static void on_signal(int) {
    g_quit = 1;
}

static void drop_subscriber(Daemon& d, int fd) {
    for (auto it = d.subscribers.begin(); it != d.subscribers.end(); ++it) {
        if (*it == fd) {
            close(*it);
            d.subscribers.erase(it);
            return;
        }
    }
}

struct PendingClient {
    int fd;
    int64_t deadline;
};

static int daemon_loop(Daemon& d) {
    std::vector<pollfd> fds;
    std::vector<PendingClient> pending;
    const int wayland_fd = wl_display_get_fd(d.display);
    const int schedule_fd = timerfd_create(CLOCK_REALTIME, TFD_CLOEXEC | TFD_NONBLOCK);
    if (schedule_fd < 0) {
        daemon_log(std::string("cannot create schedule timer: ") + std::strerror(errno));
        return 1;
    }

    // Keep signal delivery and the transition into ppoll atomic.
    sigset_t stop_signals, previous_mask;
    sigemptyset(&stop_signals);
    sigaddset(&stop_signals, SIGINT);
    sigaddset(&stop_signals, SIGTERM);
    if (sigprocmask(SIG_BLOCK, &stop_signals, &previous_mask) < 0) {
        daemon_log(std::string("cannot block shutdown signals: ") + std::strerror(errno));
        close(schedule_fd);
        return 1;
    }
    sigset_t wait_mask = previous_mask;
    sigdelset(&wait_mask, SIGINT);
    sigdelset(&wait_mask, SIGTERM);

    while (!d.quit && !g_quit) {
        if (wl_display_dispatch_pending(d.display) < 0) {
            daemon_log("Wayland connection lost");
            d.exit_code = 1;
            break;
        }
        if (d.schedule_dirty && !arm_schedule(d, schedule_fd)) {
            d.exit_code = 1;
            break;
        }
        if (!flush_wayland(d)) {
            daemon_log(std::string("cannot flush Wayland: ") + std::strerror(errno));
            d.exit_code = 1;
            break;
        }
        if (d.fading && !d.needs_flush) {
            fade_tick(d, monotonic_ms());
            if (!d.fading)
                broadcast_state(d);
        }

        fds.clear();
        fds.push_back({d.listen_fd, static_cast<short>(pending.size() < kMaxPendingClients ? POLLIN : 0), 0});
        fds.push_back({wayland_fd, static_cast<short>(POLLIN | (d.needs_flush ? POLLOUT : 0)), 0});
        fds.push_back({schedule_fd, POLLIN, 0});
        const size_t pending_start = fds.size();
        for (const PendingClient& client : pending)
            fds.push_back({client.fd, POLLIN, 0});
        const size_t subscriber_start = fds.size();
        for (int subscriber : d.subscribers)
            fds.push_back({subscriber, POLLIN, 0});

        int timeout = -1;
        const int64_t now = monotonic_ms();
        const auto limit_timeout = [&](int64_t deadline) {
            const int remaining = static_cast<int>(std::max<int64_t>(0, deadline - now));
            timeout = timeout < 0 ? remaining : std::min(timeout, remaining);
        };
        if (d.fading && !d.needs_flush)
            limit_timeout(d.next_frame);
        if (!pending.empty())
            limit_timeout(pending.front().deadline);

        const timespec delay{timeout / 1000, (timeout % 1000) * 1000000L};
        int rc = ppoll(fds.data(), fds.size(), timeout < 0 ? nullptr : &delay, &wait_mask);
        if (rc < 0) {
            if (errno == EINTR)
                continue;
            daemon_log(std::string("poll: ") + std::strerror(errno));
            d.exit_code = 1;
            break;
        }
        if (fds[0].revents & (POLLHUP | POLLERR | POLLNVAL)) {
            daemon_log("control socket closed");
            d.exit_code = 1;
            break;
        }
        if (fds[1].revents & (POLLIN | POLLHUP | POLLERR | POLLNVAL)) {
            if (wl_display_dispatch(d.display) < 0) {
                daemon_log("Wayland connection lost");
                d.exit_code = 1;
                break;
            }
        }

        for (size_t i = subscriber_start; i < fds.size(); i++) {
            const pollfd& subscriber = fds[i];
            if (subscriber.revents & (POLLHUP | POLLERR | POLLNVAL)) {
                drop_subscriber(d, subscriber.fd);
            } else if (subscriber.revents & POLLIN) {
                char scratch[64];
                const ssize_t got = recv(subscriber.fd, scratch, sizeof(scratch), MSG_DONTWAIT);
                if (got == 0 || (got < 0 && errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR))
                    drop_subscriber(d, subscriber.fd);
            }
        }

        if (fds[2].revents) {
            uint64_t expirations;
            const ssize_t count = read(schedule_fd, &expirations, sizeof(expirations));
            // An absolute realtime timer reports ECANCELED after the clock is set.
            if (count < 0 && errno != ECANCELED && errno != EAGAIN && errno != EINTR) {
                daemon_log(std::string("cannot read schedule timer: ") + std::strerror(errno));
                d.exit_code = 1;
                break;
            }
            if (!arm_schedule(d, schedule_fd)) {
                d.exit_code = 1;
                break;
            }
        }

        const int64_t received_at = monotonic_ms();
        size_t remaining = 0;
        for (size_t i = 0; i < pending.size(); i++) {
            const PendingClient client = pending[i];
            const short events = fds[pending_start + i].revents;
            if (!d.quit && (events & POLLIN)) {
                if (!handle_client(d, client.fd))
                    close(client.fd);
            } else if (events || received_at >= client.deadline) {
                close(client.fd);
            } else {
                pending[remaining++] = client;
            }
        }
        pending.resize(remaining);

        if (!d.quit && (fds[0].revents & POLLIN)) {
            // Bound accept work per iteration so Wayland and timers can make progress.
            for (size_t i = 0; i < 16 && pending.size() < kMaxPendingClients; i++) {
                const int client = accept4(d.listen_fd, nullptr, nullptr, SOCK_CLOEXEC | SOCK_NONBLOCK);
                if (client < 0) {
                    if (errno != EINTR && errno != EAGAIN && errno != EWOULDBLOCK)
                        daemon_log(std::string("accept: ") + std::strerror(errno));
                    break;
                }
                if (peer_is_self(client))
                    pending.push_back({client, monotonic_ms() + kRequestTimeoutMs});
                else
                    close(client);
            }
        }
    }

    close(schedule_fd);
    sigprocmask(SIG_SETMASK, &previous_mask, nullptr);
    if (g_quit)
        daemon_log("shutdown signal received");
    for (const PendingClient& client : pending)
        close(client.fd);
    return d.exit_code;
}

static void install_daemon_signals() {
    struct sigaction sa{};
    sa.sa_handler = on_signal;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGINT, &sa, nullptr);
    sigaction(SIGTERM, &sa, nullptr);
    std::signal(SIGPIPE, SIG_IGN);
}

static int run_daemon() {
    prctl(PR_SET_NAME, "wshift", 0, 0, 0);
    install_daemon_signals();
    g_log_config_warnings = true;
    daemon_log("daemon starting (pid=" + std::to_string(static_cast<long long>(getpid())) + ")");
    std::string err;
    if (!mkdir_p(runtime_dir(), 0700)) {
        err = std::string("cannot create runtime directory: ") + std::strerror(errno);
        daemon_log(err);
        return 1;
    }

    FileLock daemon_lock;
    bool busy = false;
    if (!daemon_lock.acquire(daemon_lock_path(), LOCK_NB, err, &busy)) {
        if (busy)
            return 0;
        write_startup_error(err);
        daemon_log(err);
        return 1;
    }
    const std::string sock = socket_path();
    const int existing = try_connect(sock);
    if (existing >= 0) {
        close(existing);
        daemon_log("daemon already running");
        return 0;
    }
    clear_startup_error();

    Daemon d;
    d.cfg = load_config();

    if (!wayland_init(d, err)) {
        write_startup_error(err);
        daemon_log(err);
        wayland_teardown(d, false);
        return 1;
    }

    d.current = identity_matrix();
    if (!apply_matrix(d, d.current)) {
        err = "cannot apply the color transform";
        write_startup_error(err);
        daemon_log(err);
        wayland_teardown(d, false);
        return 1;
    }

    if (!create_listen_socket(sock, d.listen_fd, err)) {
        write_startup_error(err);
        daemon_log(err);
        wayland_teardown(d, true);
        return 1;
    }
    struct stat socket_stat{};
    const bool socket_identity_known = stat(sock.c_str(), &socket_stat) == 0;
    clear_startup_error();

    daemon_log("daemon ready: outputs=" + std::to_string(d.outputs.size()) +
               ", enabled=" + std::string(d.cfg.enabled ? "on" : "off") +
               ", schedule=" + std::string(d.cfg.schedule.enabled ? "on" : "off") +
               ", pid=" + std::to_string(static_cast<long long>(getpid())));

    apply_current(d);

    const int code = daemon_loop(d);
    daemon_log("daemon stopped (exit code " + std::to_string(code) + ")");
    for (int subscriber : d.subscribers)
        close(subscriber);
    d.subscribers.clear();
    wayland_teardown(d, true);
    if (d.listen_fd >= 0)
        close(d.listen_fd);
    if (socket_identity_known) {
        struct stat current{};
        if (stat(sock.c_str(), &current) == 0 && current.st_dev == socket_stat.st_dev &&
            current.st_ino == socket_stat.st_ino)
            unlink(sock.c_str());
    }
    return code;
}

// ---- CLI ------------------------------------------------------------------

struct Options {
    enum class Cmd {
        None, Status, On, Off, Toggle, Set, Inc, Dec, Gamma, Apply, Flush,
        ScheduleOn, ScheduleOff, ProfileList, ProfileAdd, ProfileSet, ProfileRemove,
        Quit, Daemon, Help, Version,
    };
    Cmd cmd = Cmd::None;
    bool json = false;
    int value = 0;
    std::string name;
    int start = 0;
    int end = 0;
    int profile_temperature = kDefaultKelvin;
    int profile_gamma = kDefaultGamma;
    bool has_profile_gamma = false;
};

struct DaemonReply {
    bool ok = false;
    std::string code;
    std::string message;
    json_object* data = nullptr;

    ~DaemonReply() {
        if (data)
            json_object_put(data);
    }
    DaemonReply() = default;
    DaemonReply(const DaemonReply&) = delete;
    DaemonReply& operator=(const DaemonReply&) = delete;

    json_object* take_data() {
        json_object* out = data;
        data = nullptr;
        return out;
    }
};

static int try_connect(const std::string& path) {
    if (path.size() + 1 > sizeof(sockaddr_un::sun_path)) {
        errno = ENAMETOOLONG;
        return -1;
    }
    const int fd = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
    if (fd < 0)
        return -1;
    sockaddr_un addr{};
    addr.sun_family = AF_UNIX;
    std::memcpy(addr.sun_path, path.c_str(), path.size() + 1);
    if (connect(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) < 0 ||
        fcntl(fd, F_SETFL, 0) < 0) {
        const int failure = errno;
        close(fd);
        errno = failure;
        return -1;
    }
    struct timeval tv{2, 0};
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
    return fd;
}

static bool parse_number(const std::string& text, int& out, bool allow_kelvin_suffix = false) {
    std::string s = text;
    if (allow_kelvin_suffix && !s.empty() && (s.back() == 'k' || s.back() == 'K'))
        s.pop_back();
    if (s.empty())
        return false;
    errno = 0;
    char* end = nullptr;
    long v = std::strtol(s.c_str(), &end, 10);
    if (errno != 0 || !end || *end != '\0' || v < -1000000 || v > 1000000)
        return false;
    out = static_cast<int>(v);
    return true;
}

static bool is_signed_number(const std::string& s) {
    if (s.size() < 2 || (s[0] != '+' && s[0] != '-'))
        return false;
    for (size_t i = 1; i < s.size(); i++)
        if (s[i] < '0' || s[i] > '9')
            return false;
    return true;
}

static bool option_takes_separate_value(const std::string& arg) {
    return arg == "-t" || arg == "--temperature" ||
           arg == "-s" || arg == "--set" ||
           arg == "-g" || arg == "--gamma" ||
           arg == "-A" || arg == "--set-active";
}

static bool parse_command(const std::vector<std::string>& words, Options& opt, std::string& err) {
    if (words.empty()) {
        err = "missing command";
        return false;
    }
    const std::string& c = words[0];
    const size_t n = words.size();
    auto no_args = [&]() {
        if (n != 1) {
            err = c + " does not take arguments";
            return false;
        }
        return true;
    };

    if (c == "status") {
        if (!no_args())
            return false;
        opt.cmd = Options::Cmd::Status;
    } else if (c == "on" || c == "enable") {
        if (!no_args())
            return false;
        opt.cmd = Options::Cmd::On;
    } else if (c == "off" || c == "disable") {
        if (!no_args())
            return false;
        opt.cmd = Options::Cmd::Off;
    } else if (c == "toggle") {
        if (!no_args())
            return false;
        opt.cmd = Options::Cmd::Toggle;
    } else if (c == "set" || c == "temp" || c == "temperature") {
        int v = 0;
        if (n != 2 || !parse_number(words[1], v, true)) {
            err = "set requires a temperature between 1000 and 20000 K";
            return false;
        }
        if (v < kMinKelvin || v > kMaxKelvin) {
            err = "temperature must be between 1000 and 20000 K";
            return false;
        }
        opt.cmd = Options::Cmd::Set;
        opt.value = v;
    } else if (c == "inc" || c == "raise") {
        int v = kStep;
        if (n > 2 || (n == 2 && !parse_number(words[1], v))) {
            err = "inc takes an optional positive step";
            return false;
        }
        if (v < 1 || v > 10000) {
            err = "step must be between 1 and 10000 K";
            return false;
        }
        opt.cmd = Options::Cmd::Inc;
        opt.value = v;
    } else if (c == "dec" || c == "lower") {
        int v = kStep;
        if (n > 2 || (n == 2 && !parse_number(words[1], v))) {
            err = "dec takes an optional positive step";
            return false;
        }
        if (v < 1 || v > 10000) {
            err = "step must be between 1 and 10000 K";
            return false;
        }
        opt.cmd = Options::Cmd::Dec;
        opt.value = v;
    } else if (c == "gamma") {
        int v = 0;
        if (n != 2 || !parse_number(words[1], v)) {
            err = "gamma requires a percentage between 0 and 200";
            return false;
        }
        if (v < kMinGamma || v > kMaxGamma) {
            err = "gamma must be between 0 and 200";
            return false;
        }
        opt.cmd = Options::Cmd::Gamma;
        opt.value = v;
    } else if (c == "apply") {
        if (!no_args())
            return false;
        opt.cmd = Options::Cmd::Apply;
    } else if (c == "schedule") {
        if (n == 1 || (n == 2 && words[1] == "status")) {
            opt.cmd = Options::Cmd::Status;
        } else if (n == 2 && (words[1] == "on" || words[1] == "off")) {
            opt.cmd = words[1] == "on" ? Options::Cmd::ScheduleOn : Options::Cmd::ScheduleOff;
        } else {
            err = "usage: schedule [on|off]";
            return false;
        }
    } else if (c == "profile") {
        auto valid_name = [&](const std::string& name) {
            if (name.empty()) {
                err = "profile name must not be empty";
                return false;
            }
            if (name.size() > 64) {
                err = "profile name must be 64 characters or fewer";
                return false;
            }
            if (has_control_chars(name)) {
                err = "profile name must not contain control characters";
                return false;
            }
            return true;
        };

        if (n == 1 || (n == 2 && words[1] == "list")) {
            opt.cmd = Options::Cmd::ProfileList;
        } else if (n == 3 && words[1] == "remove") {
            if (!valid_name(words[2]))
                return false;
            opt.cmd = Options::Cmd::ProfileRemove;
            opt.name = words[2];
        } else if ((n == 6 || n == 7) && (words[1] == "add" || words[1] == "set")) {
            if (!valid_name(words[2]))
                return false;
            int start = 0;
            int end = 0;
            if (!parse_hhmm(words[3], start) || !parse_hhmm(words[4], end)) {
                err = "profile times must be HH:MM";
                return false;
            }
            if (start == end) {
                err = "profile start and end must differ";
                return false;
            }
            int temperature = 0;
            if (!parse_number(words[5], temperature, true)) {
                err = "profile temperature must be between 1000 and 20000 K";
                return false;
            }
            if (temperature < kMinKelvin || temperature > kMaxKelvin) {
                err = "temperature must be between 1000 and 20000 K";
                return false;
            }
            int gamma = kDefaultGamma;
            bool has_gamma = false;
            if (n == 7) {
                if (!parse_number(words[6], gamma)) {
                    err = "gamma requires a percentage between 0 and 200";
                    return false;
                }
                if (gamma < kMinGamma || gamma > kMaxGamma) {
                    err = "gamma must be between 0 and 200";
                    return false;
                }
                has_gamma = true;
            }
            opt.cmd = words[1] == "add" ? Options::Cmd::ProfileAdd : Options::Cmd::ProfileSet;
            opt.name = words[2];
            opt.start = start;
            opt.end = end;
            opt.profile_temperature = temperature;
            opt.profile_gamma = gamma;
            opt.has_profile_gamma = has_gamma;
        } else {
            err = "usage: profile [list|add <name> <start> <end> <K> [gamma]|set <name> <start> <end> <K> [gamma]|remove <name>]";
            return false;
        }
    } else if (c == "flush") {
        if (!no_args())
            return false;
        opt.cmd = Options::Cmd::Flush;
    } else if (c == "quit" || c == "stop") {
        if (!no_args())
            return false;
        opt.cmd = Options::Cmd::Quit;
    } else if (c == "daemon") {
        if (!no_args())
            return false;
        opt.cmd = Options::Cmd::Daemon;
    } else if (c == "help") {
        if (!no_args())
            return false;
        opt.cmd = Options::Cmd::Help;
    } else if (c == "version") {
        if (!no_args())
            return false;
        opt.cmd = Options::Cmd::Version;
    } else {
        err = "unknown command: " + c;
        return false;
    }
    return true;
}

static bool parse_cli(int argc, char** argv, Options& opt, std::string& err) {
    std::vector<std::string> storage;
    storage.emplace_back(argv[0] ? argv[0] : "wshift");
    bool saw_command = false;
    bool next_is_option_value = false;
    for (int i = 1; i < argc; i++) {
        std::string arg = argv[i];
        if (next_is_option_value) {
            storage.push_back(arg);
            next_is_option_value = false;
            continue;
        }
        if (!saw_command && is_signed_number(arg)) {
            storage.emplace_back(arg[0] == '+' ? "inc" : "dec");
            storage.emplace_back(arg.substr(1));
            saw_command = true;
            continue;
        }
        storage.push_back(arg);
        if (option_takes_separate_value(arg))
            next_is_option_value = true;
        else if (arg.empty() || arg[0] != '-' || arg == "-")
            saw_command = true;
    }
    std::vector<char*> args;
    args.reserve(storage.size());
    for (std::string& s : storage)
        args.push_back(s.data());

    static const struct option long_options[] = {
        {"json", no_argument, nullptr, 'j'},
        {"temperature", required_argument, nullptr, 't'},
        {"set", required_argument, nullptr, 's'},
        {"gamma", required_argument, nullptr, 'g'},
        {"set-active", required_argument, nullptr, 'A'},
        {"identity", no_argument, nullptr, 'i'},
        {"toggle", no_argument, nullptr, 1000},
        {"flush", no_argument, nullptr, 1001},
        {"help", no_argument, nullptr, 'h'},
        {"version", no_argument, nullptr, 'V'},
        {nullptr, 0, nullptr, 0},
    };

    Options::Cmd flag_cmd = Options::Cmd::None;
    int flag_value = 0;
    bool informational = false;

    optind = 1;
    opterr = 0;
    int c;
    while ((c = getopt_long(static_cast<int>(args.size()), args.data(), "t:s:g:A:ijhV", long_options, nullptr)) != -1) {
        switch (c) {
        case 'j':
            opt.json = true;
            break;
        case 'h':
            opt.cmd = Options::Cmd::Help;
            informational = true;
            break;
        case 'V':
            opt.cmd = Options::Cmd::Version;
            informational = true;
            break;
        case 'i':
            flag_cmd = Options::Cmd::Off;
            break;
        case 1000:
            flag_cmd = Options::Cmd::Toggle;
            break;
        case 1001:
            flag_cmd = Options::Cmd::Flush;
            break;
        case 't':
        case 's': {
            int v = 0;
            if (!parse_number(optarg, v, true)) {
                err = "invalid temperature";
                return false;
            }
            if (v < kMinKelvin || v > kMaxKelvin) {
                err = "temperature must be between 1000 and 20000 K";
                return false;
            }
            flag_cmd = Options::Cmd::Set;
            flag_value = v;
            break;
        }
        case 'g': {
            int v = 0;
            if (!parse_number(optarg, v)) {
                err = "invalid gamma";
                return false;
            }
            if (v < kMinGamma || v > kMaxGamma) {
                err = "gamma must be between 0 and 200";
                return false;
            }
            flag_cmd = Options::Cmd::Gamma;
            flag_value = v;
            break;
        }
        case 'A':
            if (std::strcmp(optarg, "1") == 0)
                flag_cmd = Options::Cmd::On;
            else if (std::strcmp(optarg, "0") == 0)
                flag_cmd = Options::Cmd::Off;
            else {
                err = "--set-active expects 0 or 1";
                return false;
            }
            break;
        default:
            err = "invalid option (try --help)";
            return false;
        }
    }

    if (informational)
        return true;

    if (optind < static_cast<int>(args.size())) {
        if (flag_cmd != Options::Cmd::None) {
            err = "conflicting commands";
            return false;
        }
        std::vector<std::string> words;
        for (int i = optind; i < static_cast<int>(args.size()); i++)
            words.emplace_back(args[i]);
        return parse_command(words, opt, err);
    }

    opt.cmd = flag_cmd;
    opt.value = flag_value;
    if (opt.cmd == Options::Cmd::None)
        opt.cmd = Options::Cmd::Help;
    return true;
}

static void help_row(FILE* out, const char* command, const char* description) {
    std::fprintf(out, "  %-20s%s\n", command, description);
}

static void help_wide(FILE* out, const char* command, const char* description) {
    std::fprintf(out, "  %-46s%s\n", command, description);
}

static void print_help(FILE* out) {
    std::fputs(
        "Usage: wshift [command] [options]\n"
        "\n"
        "Commands:\n",
        out);
    help_row(out, "status", "Show the current state");
    help_row(out, "on", "Enable the blue-light filter");
    help_row(out, "off", "Disable the filter");
    help_row(out, "toggle", "Toggle the filter");
    help_row(out, "set <K>", "Set the color temperature (1000-20000 K)");
    help_row(out, "inc [K]", "Raise the temperature by K (default 100)");
    help_row(out, "dec [K]", "Lower the temperature by K (default 100)");
    help_row(out, "gamma <percent>", "Set gamma (0-200)");
    help_row(out, "apply", "Re-apply the saved configuration");
    help_row(out, "flush", "Erase the daemon log");
    help_row(out, "quit", "Stop the background daemon");

    std::fputs("\nProfiles and schedule:\n", out);
    help_wide(out, "profile list", "List profiles");
    help_wide(out, "profile add <name> <start> <end> <K> [gamma]", "Add a profile");
    help_wide(out, "profile set <name> <start> <end> <K> [gamma]", "Update a profile");
    help_wide(out, "profile remove <name>", "Remove a profile");
    help_wide(out, "schedule on|off", "Enable automatic switching");
    std::fputs("\n", out);
    std::fputs("  Times are local HH:MM; a profile may wrap midnight.\n", out);
    std::fputs("  Profiles must not overlap.\n", out);

    std::fputs("\nOptions:\n", out);
    help_row(out, "-j, --json", "Print machine-readable JSON");
    help_row(out, "-t, --temperature K", "Same as 'set K'");
    help_row(out, "-s, --set K", "Same as 'set K'");
    help_row(out, "-g, --gamma PCT", "Same as 'gamma PCT'");
    help_row(out, "-A, --set-active B", "'1' enables, '0' disables");
    help_row(out, "-i, --identity", "Same as 'off'");
    help_row(out, "    --toggle", "Same as 'toggle'");
    help_row(out, "    --flush", "Same as 'flush'");
    help_row(out, "-h, --help", "Show this help");
    help_row(out, "-V, --version", "Show the version");

    std::fputs("\nShortcuts:\n", out);
    help_row(out, "+100, -100", "Raise or lower the temperature");
}

static int exit_code_for(const std::string& code) {
    return (code == "usage" || code == "invalid-argument") ? 2 : 1;
}

static int fail(const std::string& code, const std::string& message, bool json) {
    if (json) {
        print_json(frame_error(code, message), stderr);
    } else {
        std::fprintf(stderr, "wshift: %s\n", message.c_str());
    }
    return exit_code_for(code);
}

static bool daemon_request(const std::string& payload, DaemonReply& reply, std::string& err,
                           bool* connected = nullptr) {
    int fd = try_connect(socket_path());
    if (fd < 0) {
        err = "daemon is not running";
        return false;
    }
    if (connected)
        *connected = true;
    if (!send_all(fd, payload.data(), payload.size(), 0)) {
        close(fd);
        err = "cannot send request to daemon";
        return false;
    }
    char buf[65536];
    ssize_t n;
    do {
        n = recv(fd, buf, sizeof(buf) - 1, MSG_TRUNC);
    } while (n < 0 && errno == EINTR);
    close(fd);
    if (n > static_cast<ssize_t>(sizeof(buf) - 1)) {
        err = "daemon response is too large";
        return false;
    }
    if (n <= 0) {
        err = "daemon did not respond";
        return false;
    }
    buf[n] = '\0';
    json_object* root = json_tokener_parse(buf);
    if (!root) {
        err = "invalid response from daemon";
        return false;
    }
    if (json_bool(root, "ok", false)) {
        json_object* data = nullptr;
        if (json_object_object_get_ex(root, "data", &data))
            reply.data = json_object_get(data);
        reply.ok = true;
    } else {
        json_object* e = nullptr;
        if (json_object_object_get_ex(root, "error", &e) && json_object_is_type(e, json_type_object)) {
            json_object* code = nullptr;
            json_object* message = nullptr;
            if (json_object_object_get_ex(e, "code", &code) && json_object_is_type(code, json_type_string))
                reply.code = json_object_get_string(code);
            if (json_object_object_get_ex(e, "message", &message) && json_object_is_type(message, json_type_string))
                reply.message = json_object_get_string(message);
        }
        if (reply.code.empty())
            reply.code = "protocol";
        if (reply.message.empty())
            reply.message = "daemon error";
    }
    json_object_put(root);
    return true;
}

static bool start_daemon(std::string& err, std::string& code) {
    pid_t pid = fork();
    if (pid < 0) {
        err = std::string("cannot start daemon: ") + std::strerror(errno);
        code = "daemon";
        return false;
    }
    if (pid == 0) {
        setsid();
        int null_fd = open("/dev/null", O_RDWR | O_CLOEXEC);
        if (null_fd >= 0) {
            dup2(null_fd, STDIN_FILENO);
            dup2(null_fd, STDOUT_FILENO);
            dup2(null_fd, STDERR_FILENO);
            if (null_fd > STDERR_FILENO)
                close(null_fd);
        }
        execl("/proc/self/exe", "wshift", "daemon", static_cast<char*>(nullptr));
        _exit(127);
    }

    const std::string sock = socket_path();
    bool child_exited = false;
    int child_status = 0;
    const std::string lock_path = daemon_lock_path();
    for (int i = 0; i < 250; i++) {
        int fd = try_connect(sock);
        if (fd >= 0) {
            close(fd);
            return true;
        }
        if (!child_exited && waitpid(pid, &child_status, WNOHANG) == pid) {
            child_exited = true;
            if (!WIFEXITED(child_status) || WEXITSTATUS(child_status) != 0)
                break;
        }
        // A successful child exit can mean another process took ownership of
        // startup. Stop waiting if that process has already released its lock.
        if (child_exited) {
            FileLock startup_lock;
            std::string lock_error;
            if (startup_lock.acquire(lock_path, LOCK_NB, lock_error))
                break;
        }
        struct timespec ts{0, 20 * 1000 * 1000};
        nanosleep(&ts, nullptr);
    }

    std::string message;
    if (child_exited && WIFEXITED(child_status) && WEXITSTATUS(child_status) == 127)
        message = "cannot execute daemon";
    else
        message = read_startup_error();
    if (message.empty()) {
        int status = 0;
        if (child_exited || waitpid(pid, &status, WNOHANG) == pid)
            message = "daemon exited during startup";
        else
            message = "daemon did not start";
    }
    code = message.find("CTM") != std::string::npos ? "blocked" : "daemon";
    err = message;
    return false;
}

static bool ensure_daemon(std::string& err, std::string& code) {
    int fd = try_connect(socket_path());
    if (fd >= 0) {
        close(fd);
        return true;
    }
    code = "daemon";
    return start_daemon(err, code);
}

static void print_human_short(json_object* data) {
    const bool enabled = json_bool(data, "enabled", false);
    const int temperature = json_int(data, "temperature", kDefaultKelvin);
    const int gamma = json_int(data, "gamma", kDefaultGamma);
    if (enabled)
        std::printf("Night light on: %d K, gamma %d%%\n", temperature, gamma);
    else
        std::printf("Night light off: %d K stored\n", temperature);
}

static void print_profiles_array(json_object* container) {
    json_object* profiles = nullptr;
    if (!json_object_object_get_ex(container, "profiles", &profiles) ||
        !json_object_is_type(profiles, json_type_array))
        return;

    const size_t count = json_object_array_length(profiles);
    if (count == 0) {
        std::puts("  (no profiles)");
        return;
    }

    size_t width = 12;
    for (size_t i = 0; i < count; i++) {
        std::string name;
        if (json_string_value(json_object_array_get_idx(profiles, i), "name", name) && name.size() > width)
            width = name.size();
    }

    for (size_t i = 0; i < count; i++) {
        json_object* profile = json_object_array_get_idx(profiles, i);
        std::string name;
        std::string start;
        std::string end;
        json_string_value(profile, "name", name);
        json_string_value(profile, "start", start);
        json_string_value(profile, "end", end);
        const int temperature = json_int(profile, "temperature", kDefaultKelvin);
        const int gamma = json_int(profile, "gamma", kDefaultGamma);
        std::printf("  %-*s  %s-%s  %d K  %d%%\n", static_cast<int>(width), name.c_str(),
                    start.c_str(), end.c_str(), temperature, gamma);
    }
}

static void print_schedule(json_object* data) {
    json_object* schedule = nullptr;
    if (!json_object_object_get_ex(data, "schedule", &schedule) ||
        !json_object_is_type(schedule, json_type_object))
        return;

    std::string error;
    json_string_value(schedule, "error", error);
    if (!error.empty()) {
        std::printf("Schedule: invalid - %s\n", error.c_str());
        return;
    }

    const bool enabled = json_bool(schedule, "enabled", false);
    std::string active;
    json_string_value(schedule, "active", active);
    if (enabled)
        std::printf("Schedule: on, active \"%s\"\n", active.empty() ? "manual" : active.c_str());
    else
        std::puts("Schedule: off");
    print_profiles_array(schedule);
}

static void print_profile_list(json_object* data) {
    std::string error;
    json_string_value(data, "error", error);
    if (!error.empty()) {
        std::printf("Profiles: invalid - %s\n", error.c_str());
        return;
    }

    const bool enabled = json_bool(data, "enabled", false);
    std::string active;
    json_string_value(data, "active", active);
    std::printf("Profiles (%s):\n", enabled ? "schedule on" : "schedule off");
    print_profiles_array(data);
    std::printf("Active: %s\n", active.empty() ? "manual" : active.c_str());
}

static void print_human_status(json_object* data) {
    const bool enabled = json_bool(data, "enabled", false);
    const int temperature = json_int(data, "temperature", kDefaultKelvin);
    const int gamma = json_int(data, "gamma", kDefaultGamma);
    const bool daemon = json_bool(data, "daemon", false);
    const bool blocked = json_bool(data, "blocked", false);
    const bool fading = json_bool(data, "fading", false);
    const int outputs = json_int(data, "outputs", 0);

    if (enabled)
        std::printf("Night light: on (%d K, gamma %d%%)\n", temperature, gamma);
    else
        std::printf("Night light: off (%d K stored)\n", temperature);

    print_schedule(data);

    if (blocked)
        std::printf("Daemon: blocked by another CTM manager\n");
    else if (daemon)
        std::printf("Daemon: running (%d output%s)%s\n", outputs, outputs == 1 ? "" : "s", fading ? " - fading" : "");
    else
        std::printf("Daemon: not running%s\n", enabled ? " - filter inactive" : "");
}

static bool mutate_config(Config& cfg, const Options& opt, std::string& err) {
    switch (opt.cmd) {
    case Options::Cmd::On:
        cfg.enabled = true;
        break;
    case Options::Cmd::Off:
        cfg.enabled = false;
        break;
    case Options::Cmd::Toggle:
        cfg.enabled = !cfg.enabled;
        break;
    case Options::Cmd::Set:
        set_active_temperature(cfg, opt.value);
        break;
    case Options::Cmd::Inc:
        adjust_active_temperature(cfg, opt.value);
        break;
    case Options::Cmd::Dec:
        adjust_active_temperature(cfg, -opt.value);
        break;
    case Options::Cmd::Gamma:
        set_active_gamma(cfg, opt.value);
        break;
    case Options::Cmd::Apply:
        break;
    case Options::Cmd::ScheduleOn:
        if (!cfg.schedule_error.empty()) {
            err = "cannot enable schedule: " + cfg.schedule_error;
            return false;
        }
        cfg.schedule_present = true;
        cfg.schedule.enabled = true;
        break;
    case Options::Cmd::ScheduleOff:
        cfg.schedule_present = true;
        cfg.schedule.enabled = false;
        break;
    case Options::Cmd::ProfileAdd: {
        for (const Profile& profile : cfg.schedule.profiles) {
            if (profile.name == opt.name) {
                err = "profile '" + opt.name + "' already exists";
                return false;
            }
        }
        const Profile profile{opt.name, opt.start, opt.end, opt.profile_temperature,
                              opt.has_profile_gamma ? opt.profile_gamma : kDefaultGamma};
        cfg.schedule.profiles.push_back(profile);
        std::string verr;
        if (!validate_profiles(cfg.schedule.profiles, verr)) {
            cfg.schedule.profiles.pop_back();
            err = verr;
            return false;
        }
        cfg.schedule_present = true;
        cfg.schedule_error.clear();
        break;
    }
    case Options::Cmd::ProfileSet: {
        Profile* target = nullptr;
        for (Profile& profile : cfg.schedule.profiles) {
            if (profile.name == opt.name) {
                target = &profile;
                break;
            }
        }
        if (!target) {
            err = "unknown profile '" + opt.name + "'";
            return false;
        }
        target->start = opt.start;
        target->end = opt.end;
        target->temperature = opt.profile_temperature;
        if (opt.has_profile_gamma)
            target->gamma = opt.profile_gamma;
        std::string verr;
        if (!validate_profiles(cfg.schedule.profiles, verr)) {
            err = verr;
            return false;
        }
        cfg.schedule_present = true;
        cfg.schedule_error.clear();
        break;
    }
    case Options::Cmd::ProfileRemove: {
        auto it = std::find_if(cfg.schedule.profiles.begin(), cfg.schedule.profiles.end(),
                               [&](const Profile& profile) { return profile.name == opt.name; });
        if (it == cfg.schedule.profiles.end()) {
            err = "unknown profile '" + opt.name + "'";
            return false;
        }
        cfg.schedule.profiles.erase(it);
        std::string verr;
        if (!validate_profiles(cfg.schedule.profiles, verr)) {
            err = verr;
            return false;
        }
        cfg.schedule_present = true;
        cfg.schedule_error.clear();
        break;
    }
    default:
        err = "unsupported command";
        return false;
    }
    return true;
}

static int cmd_status(const Options& opt) {
    std::string err;
    DaemonReply reply;
    bool connected = false;
    if (daemon_request(R"({"v":1,"cmd":"status"})", reply, err, &connected)) {
        if (!reply.ok)
            return fail(reply.code, reply.message, opt.json);
    } else if (connected) {
        return fail("daemon", err, opt.json);
    }

    json_object* data = reply.take_data();
    if (!data) {
        const Config cfg = load_config();
        std::string active;
        const Profile profile = active_profile(cfg, &active);
        data = make_status_data(cfg, profile, active, false, false, 0, false, 0);
    }

    if (opt.json) {
        print_json(frame_ok(data), stdout);
    } else {
        print_human_status(data);
        json_object_put(data);
    }
    return 0;
}

static bool is_profile_command(Options::Cmd cmd) {
    return cmd == Options::Cmd::ProfileAdd || cmd == Options::Cmd::ProfileSet ||
           cmd == Options::Cmd::ProfileRemove;
}

static int cmd_profile_list(const Options& opt) {
    std::string err;
    DaemonReply reply;
    bool connected = false;
    if (daemon_request(R"({"v":1,"cmd":"profile","action":"list"})", reply, err, &connected)) {
        if (!reply.ok)
            return fail(reply.code, reply.message, opt.json);
    } else if (connected) {
        return fail("daemon", err, opt.json);
    }

    json_object* data = reply.take_data();
    if (!data) {
        const Config cfg = load_config();
        std::string active;
        active_profile(cfg, &active);
        data = schedule_status_json(cfg, active);
    }

    if (opt.json) {
        print_json(frame_ok(data), stdout);
    } else {
        print_profile_list(data);
        json_object_put(data);
    }
    return 0;
}

static int cmd_mutate(const Options& opt) {
    Config cfg;
    const bool persist = opt.cmd != Options::Cmd::Apply;
    std::string err;

    if (persist) {
        FileLock lock;
        if (!lock_config(lock, err))
            return fail("io", err, opt.json);
        cfg = load_config();
        if (!mutate_config(cfg, opt, err))
            return fail("usage", err, opt.json);
        if (!save_config(cfg, err))
            return fail("io", err, opt.json);
    }

    std::string code;
    if (!ensure_daemon(err, code)) {
        if (persist)
            err += " (config saved)";
        return fail(code, err, opt.json);
    }

    const std::string payload = persist ? R"({"v":1,"cmd":"reload"})"
                                        : R"({"v":1,"cmd":"reload","force":true})";
    DaemonReply reply;
    if (!daemon_request(payload, reply, err)) {
        if (persist)
            err += " (config saved)";
        return fail("daemon", err, opt.json);
    }
    if (!reply.ok) {
        std::string message = reply.message;
        if (persist)
            message += " (config saved)";
        return fail(reply.code, message, opt.json);
    }

    json_object* data = reply.take_data();
    if (!data) {
        if (!persist)
            cfg = load_config();
        std::string active;
        const Profile profile = active_profile(cfg, &active);
        data = make_status_data(cfg, profile, active, true, false, 0, false, 0);
    }
    if (opt.json) {
        print_json(frame_ok(data), stdout);
    } else if (is_profile_command(opt.cmd)) {
        const char* verb = opt.cmd == Options::Cmd::ProfileAdd ? "added"
                          : opt.cmd == Options::Cmd::ProfileSet ? "updated" : "removed";
        std::printf("Profile '%s' %s.\n", opt.name.c_str(), verb);
        json_object* schedule = nullptr;
        if (json_object_object_get_ex(data, "schedule", &schedule))
            print_profile_list(schedule);
        else
            print_human_short(data);
        json_object_put(data);
    } else if (opt.cmd == Options::Cmd::ScheduleOn || opt.cmd == Options::Cmd::ScheduleOff) {
        print_schedule(data);
        print_human_short(data);
        json_object_put(data);
    } else {
        print_human_short(data);
        json_object_put(data);
    }
    return 0;
}

static int cmd_flush(const Options& opt) {
    const std::string path = log_path();
    const int fd = open(path.c_str(), O_WRONLY | O_TRUNC | O_CLOEXEC);
    if (fd < 0 && errno == ENOENT) {
        if (opt.json) {
            json_object* data = json_object_new_object();
            json_add(data, "path", json_object_new_string(path.c_str()));
            json_add(data, "flushed", json_object_new_boolean(0));
            print_json(frame_ok(data), stdout);
        } else {
            std::puts("Log is already empty.");
        }
        return 0;
    }
    if (fd < 0)
        return fail("io", "cannot flush " + path + ": " + std::strerror(errno), opt.json);
    (void)fchmod(fd, 0600);
    if (close(fd) < 0)
        return fail("io", "cannot flush " + path + ": " + std::strerror(errno), opt.json);

    if (opt.json) {
        json_object* data = json_object_new_object();
        json_add(data, "path", json_object_new_string(path.c_str()));
        json_add(data, "flushed", json_object_new_boolean(1));
        print_json(frame_ok(data), stdout);
    } else {
        std::printf("Log flushed: %s\n", path.c_str());
    }
    return 0;
}

static int cmd_quit(const Options& opt) {
    int probe = try_connect(socket_path());
    if (probe < 0) {
        if (opt.json) {
            json_object* data = json_object_new_object();
            json_add(data, "running", json_object_new_boolean(0));
            print_json(frame_ok(data), stdout);
        } else {
            std::puts("Night light daemon is not running.");
        }
        return 0;
    }
    close(probe);

    std::string err;
    DaemonReply reply;
    if (!daemon_request("{\"v\":1,\"cmd\":\"quit\"}", reply, err))
        return fail("daemon", err, opt.json);
    if (!reply.ok)
        return fail(reply.code, reply.message, opt.json);

    json_object* data = reply.take_data();
    if (!data) {
        data = json_object_new_object();
        json_add(data, "running", json_object_new_boolean(0));
    }
    if (opt.json) {
        print_json(frame_ok(data), stdout);
    } else {
        json_object_put(data);
        std::puts("Night light daemon stopped.");
    }
    return 0;
}

} // namespace

int main(int argc, char** argv) {
    std::signal(SIGPIPE, SIG_IGN);

    Options opt;
    std::string err;
    if (!parse_cli(argc, argv, opt, err))
        return fail("usage", err, opt.json);

    switch (opt.cmd) {
    case Options::Cmd::Help:
        print_help(stdout);
        return 0;
    case Options::Cmd::Version:
        std::printf("wshift %s\n", kVersion);
        return 0;
    case Options::Cmd::Daemon:
        return run_daemon();
    case Options::Cmd::Status:
        return cmd_status(opt);
    case Options::Cmd::Quit:
        return cmd_quit(opt);
    case Options::Cmd::Flush:
        return cmd_flush(opt);
    case Options::Cmd::On:
    case Options::Cmd::Off:
    case Options::Cmd::Toggle:
    case Options::Cmd::Set:
    case Options::Cmd::Inc:
    case Options::Cmd::Dec:
    case Options::Cmd::Gamma:
    case Options::Cmd::Apply:
    case Options::Cmd::ScheduleOn:
    case Options::Cmd::ScheduleOff:
    case Options::Cmd::ProfileAdd:
    case Options::Cmd::ProfileSet:
    case Options::Cmd::ProfileRemove:
        return cmd_mutate(opt);
    case Options::Cmd::ProfileList:
        return cmd_profile_list(opt);
    case Options::Cmd::None:
        print_help(stdout);
        return 0;
    }
    return 0;
}
