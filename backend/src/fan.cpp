#include <cstdio>
#include <cstdlib>
#include <unistd.h>
#include <atomic>
#include <array>
#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <cctype>
#include <condition_variable>
#include <cstring>
#include <dirent.h>
#include <exception>
#include <fstream>
#include <iostream>
#include <mutex>
#include <optional>
#include <sstream>
#include <system_error>
#include <sys/un.h>
#include <sys/wait.h>
#include <thread>
#include <utility>
#include <vector>

#include <sys/stat.h>

#include "fan.hpp"
#include "util.hpp"
#include "validation.hpp"

static std::atomic<int> fan_thread_generation(0);
static std::mutex fan_state_mutex;
static std::optional<int> last_fan1_speed;
static std::optional<int> last_fan2_speed;
// Every fan speed a client asks for gets a number on arrival. Per fan, the
// newest one that was accepted: an older one still waiting for the inter-fan
// gap gives way to it. A newer one that failed leaves the older in place.
static std::atomic<int> fan_request_count(0);
static std::array<std::atomic<int>, 2> fan_accepted_request = {0, 0};
// The latest two-fan operation and how it went, and the one that is going to
// set fan 2 (0: none) with its generation; guarded by fan_state_mutex.
static int fan_pair_request = 0;
static std::string fan_pair_result = "OK";
static int fan_pair_waiting = 0;
static int fan_pair_waiting_generation = 0;
// Keep the last complete saved profile even if a paired update fails after
// fan 1. A new fan-2 target (or leaving MANUAL) resolves the partial update.
static bool fan_pair_profile_pending = false; // guarded by fan_state_mutex
struct FanPairTarget {
    std::string speed;
    int generation;
    int request;
};
static std::optional<FanPairTarget> next_fan_pair_target; // guarded by fan_state_mutex
static std::condition_variable_any fan_pair_ready;
static std::atomic<bool> fan_controller_stopping(false);
static std::mutex mode_change_mutex;
static std::string requested_mode = "AUTO";
static std::atomic<bool> fan_mode_requires_root(false);

static std::atomic<bool> better_auto_running(false);
static std::thread better_auto_thread;
static std::chrono::steady_clock::time_point better_auto_last_manual_assert;

static std::once_flag cpu_sensor_once;
static std::once_flag gpu_sensor_once;
static std::once_flag gpu_usage_once;
static std::optional<std::string> cpu_temp_path;
static std::optional<std::string> gpu_temp_path;
static std::optional<std::string> gpu_busy_path;
static std::atomic<bool> cpu_sensor_warned(false);
static std::atomic<bool> gpu_sensor_warned(false);
static std::atomic<bool> gpu_usage_warned(false);

// NVIDIA dGPUs (e.g. RTX 40-series in HP Victus) expose no amdgpu-style hwmon
// temp or /sys .../gpu_busy_percent, so the sysfs probes above find nothing.
// Fall back to nvidia-smi, but only when the dGPU is already powered — never
// wake a runtime-suspended GPU just to poll it.
static std::once_flag nvidia_probe_once;
static bool nvidia_smi_available = false;
static std::string nvidia_runtime_status_path;   // PCI power/runtime_status of the NVIDIA card
static std::atomic<bool> nvidia_probe_warned(false);

struct CpuSampleTimes {
    unsigned long long idle;
    unsigned long long total;
};
static std::mutex cpu_usage_mutex;
static std::optional<CpuSampleTimes> previous_cpu_times;

static constexpr int kBetterAutoMinRpm = 2000;
static constexpr std::array<int, 2> kBetterAutoMaxFallback = {5800, 6100};
static constexpr int kBetterAutoSteps = 8;
static constexpr std::chrono::seconds kBetterAutoTick{2};
static constexpr std::chrono::seconds kBetterAutoReapply{90};
static constexpr int kBetterAutoCooldownLevel = 5;
static constexpr std::chrono::seconds kBetterAutoCooldown{90};
static constexpr std::chrono::seconds kFanApplyGap{10};
static constexpr std::chrono::seconds kFanWatchdogInterval{90};
static constexpr const char *kSudoPath = "/usr/bin/sudo";
static constexpr const char *kFanModeHelperPath = "/usr/bin/set-fan-mode.sh";
static constexpr const char *kFanSpeedHelperPath = "/usr/bin/set-fan-speed.sh";

static std::array<std::once_flag, 2> fan_max_once;
static std::array<int, 2> fan_max_cache = kBetterAutoMaxFallback;
static std::mutex fan_apply_mutex;
static std::condition_variable fan_apply_changed;
static std::array<std::chrono::steady_clock::time_point, 2> fan_last_apply = {
    std::chrono::steady_clock::time_point::min(),
    std::chrono::steady_clock::time_point::min()
};
static std::jthread fan_pair_worker;

bool fan_control_disabled_by(const char *value)
{
    return value != nullptr && std::string(value) == "1";
}

bool fan_control_disabled()
{
    // Read once: systemd sets the variable for the whole life of the service.
    static const bool disabled = fan_control_disabled_by(std::getenv("VICTUS_NO_FAN_CONTROL"));
    return disabled;
}

std::string fan_target_support_in(const std::string &hwmon_dir)
{
    if (hwmon_dir.empty()) {
        return "UNSUPPORTED";
    }

    // The driver only creates fan*_target when the BIOS reports software fan
    // support, and Better Auto and MANUAL need both fans to be steerable.
    struct stat buffer;
    for (const char *name : {"/fan1_target", "/fan2_target"}) {
        if (stat((hwmon_dir + name).c_str(), &buffer) != 0) {
            return "UNSUPPORTED";
        }
    }
    return "SUPPORTED";
}

static bool fan_targets_supported()
{
    return fan_target_support_in(find_hwmon_directory("/sys/devices/platform/hp-wmi/hwmon")) == "SUPPORTED";
}

static constexpr const char *kFanControlDisabledError =
    "ERROR: Fan control is disabled (VICTUS_NO_FAN_CONTROL=1)";
static constexpr const char *kFanTargetsUnsupportedError =
    "ERROR: Fan speed targets are not supported on this board";

struct ThermalSnapshot {
    std::optional<double> cpu_temp_c;
    std::optional<double> gpu_temp_c;
    std::optional<double> cpu_usage_pct;
    std::optional<double> gpu_usage_pct;
};

static std::string to_lower_copy(const std::string &input)
{
    std::string lowered = input;
    std::transform(lowered.begin(), lowered.end(), lowered.begin(), [](unsigned char c) {
        return static_cast<char>(std::tolower(c));
    });
    return lowered;
}

static std::optional<std::string> find_thermal_zone_by_type(const std::vector<std::string> &hints)
{
    DIR *dir = opendir("/sys/class/thermal");
    if (!dir) {
        return std::nullopt;
    }

    std::optional<std::string> fallback;
    struct dirent *entry;
    while ((entry = readdir(dir)) != nullptr)
    {
        if (std::strncmp(entry->d_name, "thermal_zone", 12) != 0) {
            continue;
        }

        std::string base_path = std::string("/sys/class/thermal/") + entry->d_name;
        std::ifstream type_file(base_path + "/type");
        if (!type_file) {
            continue;
        }

        std::string sensor_type;
        std::getline(type_file, sensor_type);
        std::string lowered = to_lower_copy(sensor_type);

        if (!fallback) {
            fallback = base_path + "/temp";
        }

        for (const auto &hint : hints) {
            if (lowered.find(hint) != std::string::npos) {
                closedir(dir);
                return base_path + "/temp";
            }
        }
    }

    closedir(dir);
    return fallback;
}

static std::optional<std::string> find_hwmon_temp_sensor(const std::vector<std::string> &name_hints,
                                                         const std::vector<std::string> &label_hints)
{
    DIR *dir = opendir("/sys/class/hwmon");
    if (!dir) {
        return std::nullopt;
    }

    std::optional<std::string> fallback;
    struct dirent *entry;
    while ((entry = readdir(dir)) != nullptr)
    {
        if (std::strncmp(entry->d_name, "hwmon", 5) != 0) {
            continue;
        }

        std::string base_path = std::string("/sys/class/hwmon/") + entry->d_name;
        std::string name_path = base_path + "/name";
        std::ifstream name_file(name_path);
        std::string name_value;
        if (name_file) {
            std::getline(name_file, name_value);
        }
        std::string lowered_name = to_lower_copy(name_value);

        bool name_matches = false;
        for (const auto &hint : name_hints) {
            if (!hint.empty() && lowered_name.find(hint) != std::string::npos) {
                name_matches = true;
                break;
            }
        }

        DIR *inner = opendir(base_path.c_str());
        if (!inner) {
            continue;
        }

        std::vector<std::string> input_candidates;
        struct dirent *inner_entry;
        while ((inner_entry = readdir(inner)) != nullptr)
        {
            std::string file_name = inner_entry->d_name;
            if (file_name.rfind("temp", 0) != 0) {
                continue;
            }
            if (file_name.find("_input") == std::string::npos) {
                continue;
            }

            std::string input_path = base_path + "/" + file_name;
            input_candidates.push_back(input_path);

            std::string prefix = file_name.substr(0, file_name.find("_input"));
            std::string label_path = base_path + "/" + prefix + "_label";

            std::ifstream label_file(label_path);
            if (label_file) {
                std::string label_value;
                std::getline(label_file, label_value);
                std::string lowered_label = to_lower_copy(label_value);

                for (const auto &hint : label_hints) {
                    if (!hint.empty() && lowered_label.find(hint) != std::string::npos) {
                        closedir(inner);
                        closedir(dir);
                        return input_path;
                    }
                }
            }
        }
        closedir(inner);

        if (name_matches && !input_candidates.empty()) {
            closedir(dir);
            return input_candidates.front();
        }

        if (!fallback && !input_candidates.empty()) {
            fallback = input_candidates.front();
        }
    }

    closedir(dir);
    return fallback;
}

static std::optional<std::string> locate_cpu_temp_sensor()
{
    std::call_once(cpu_sensor_once, []() {
        const std::vector<std::string> hwmon_name_hints = {"k10temp", "coretemp", "zenpower", "cpu", "package", "soc"};
        const std::vector<std::string> hwmon_label_hints = {"cpu", "package", "soc"};
        cpu_temp_path = find_hwmon_temp_sensor(hwmon_name_hints, hwmon_label_hints);

        if (!cpu_temp_path) {
            const std::vector<std::string> zone_hints = {"x86_pkg", "tctl", "cpu", "soc"};
            cpu_temp_path = find_thermal_zone_by_type(zone_hints);
        }

        if (!cpu_temp_path && !cpu_sensor_warned.exchange(true)) {
            std::cerr << "better-auto: CPU thermal sensor not found; automatic mode will use default fan steps" << std::endl;
        }
    });
    return cpu_temp_path;
}

static std::optional<std::string> locate_gpu_temp_sensor()
{
    std::call_once(gpu_sensor_once, []() {
        const std::vector<std::string> hwmon_name_hints = {"amdgpu", "radeon", "nvidia", "gpu"};
        const std::vector<std::string> hwmon_label_hints = {"edge", "gpu", "junction", "hotspot"};
        gpu_temp_path = find_hwmon_temp_sensor(hwmon_name_hints, hwmon_label_hints);

        if (!gpu_temp_path) {
            const std::vector<std::string> zone_hints = {"gpu", "amdgpu", "nvidia"};
            gpu_temp_path = find_thermal_zone_by_type(zone_hints);
        }

        if (!gpu_temp_path && !gpu_sensor_warned.exchange(true)) {
            std::cerr << "better-auto: GPU thermal sensor not found; automatic mode will rely on CPU temperature" << std::endl;
        }
    });
    return gpu_temp_path;
}

static std::optional<std::string> locate_gpu_busy_file()
{
    std::call_once(gpu_usage_once, []() {
        DIR *dir = opendir("/sys/class/drm");
        if (!dir) {
            if (!gpu_usage_warned.exchange(true)) {
                std::cerr << "better-auto: /sys/class/drm unavailable; GPU usage tracking disabled" << std::endl;
            }
            return;
        }

        struct dirent *entry;
        while ((entry = readdir(dir)) != nullptr)
        {
            if (std::strncmp(entry->d_name, "card", 4) != 0) {
                continue;
            }

            std::string candidate = std::string("/sys/class/drm/") + entry->d_name + "/device/gpu_busy_percent";
            std::ifstream test(candidate);
            if (test)
            {
                gpu_busy_path = candidate;
                break;
            }
        }

        closedir(dir);
        if (!gpu_busy_path && !gpu_usage_warned.exchange(true)) {
            std::cerr << "better-auto: GPU usage source not found; automatic mode will use temperature only" << std::endl;
        }
    });
    return gpu_busy_path;
}

static std::optional<double> read_temperature_celsius(const std::optional<std::string> &path)
{
    if (!path) {
        return std::nullopt;
    }

    std::ifstream file(*path);
    if (!file) {
        return std::nullopt;
    }

    long value = 0;
    file >> value;
    if (file.fail()) {
        return std::nullopt;
    }

    return static_cast<double>(value) / 1000.0;
}

static std::optional<double> read_cpu_usage_pct()
{
    std::ifstream stat_file("/proc/stat");
    if (!stat_file) {
        return std::nullopt;
    }

    std::string line;
    std::getline(stat_file, line);
    std::istringstream iss(line);

    std::string label;
    unsigned long long user = 0, nice = 0, system = 0, idle = 0, iowait = 0, irq = 0, softirq = 0, steal = 0;
    iss >> label >> user >> nice >> system >> idle >> iowait >> irq >> softirq >> steal;
    if (label != "cpu") {
        return std::nullopt;
    }

    unsigned long long idle_all = idle + iowait;
    unsigned long long non_idle = user + nice + system + irq + softirq + steal;
    unsigned long long total = idle_all + non_idle;

    std::lock_guard<std::mutex> lock(cpu_usage_mutex);
    if (!previous_cpu_times) {
        previous_cpu_times = CpuSampleTimes{idle_all, total};
        return std::nullopt; // need a baseline before reporting usage
    }

    unsigned long long total_diff = total - previous_cpu_times->total;
    unsigned long long idle_diff = idle_all - previous_cpu_times->idle;
    previous_cpu_times = CpuSampleTimes{idle_all, total};

    if (total_diff == 0) {
        return std::nullopt;
    }

    double usage = static_cast<double>(total_diff - idle_diff) / static_cast<double>(total_diff);
    return usage * 100.0;
}

static std::optional<double> read_gpu_usage_pct()
{
    auto path = locate_gpu_busy_file();
    if (!path) {
        return std::nullopt;
    }

    std::ifstream file(*path);
    if (!file) {
        return std::nullopt;
    }

    double value = 0.0;
    file >> value;
    if (file.fail()) {
        return std::nullopt;
    }

    return value;
}

// Locate an NVIDIA discrete GPU under /sys/bus/pci and confirm nvidia-smi is
// usable. Runs once. Records the card's power/runtime_status path so callers
// can skip polling while the GPU is runtime-suspended.
static void probe_nvidia_gpu()
{
    std::call_once(nvidia_probe_once, []() {
        DIR *dir = opendir("/sys/bus/pci/devices");
        if (dir) {
            struct dirent *entry;
            while ((entry = readdir(dir)) != nullptr) {
                if (entry->d_name[0] == '.') {
                    continue;
                }
                std::string dev = std::string("/sys/bus/pci/devices/") + entry->d_name;

                std::ifstream class_file(dev + "/class");
                std::string dev_class;
                if (class_file) {
                    std::getline(class_file, dev_class);
                }
                // PCI class 0x03xxxx == display controller (VGA/3D).
                if (dev_class.rfind("0x03", 0) != 0) {
                    continue;
                }

                std::ifstream vendor_file(dev + "/vendor");
                std::string vendor;
                if (vendor_file) {
                    std::getline(vendor_file, vendor);
                }
                if (to_lower_copy(vendor).find("0x10de") != std::string::npos) { // NVIDIA
                    nvidia_runtime_status_path = dev + "/power/runtime_status";
                    break;
                }
            }
            closedir(dir);
        }

        if (nvidia_runtime_status_path.empty()) {
            return; // no NVIDIA dGPU on this machine
        }

        // Confirm nvidia-smi exists and responds; a silent probe keeps the log clean.
        if (FILE *pipe = popen("timeout 3 nvidia-smi --query-gpu=name --format=csv,noheader 2>/dev/null", "r")) {
            char buf[64];
            bool got_output = fgets(buf, sizeof(buf), pipe) != nullptr;
            int rc = pclose(pipe);
            nvidia_smi_available = got_output && rc == 0;
        }

        if (!nvidia_smi_available && !nvidia_probe_warned.exchange(true)) {
            std::cerr << "better-auto: NVIDIA dGPU present but nvidia-smi unavailable; GPU sensing disabled" << std::endl;
        }
    });
}

static bool nvidia_gpu_is_powered()
{
    if (nvidia_runtime_status_path.empty()) {
        return false;
    }
    std::ifstream status_file(nvidia_runtime_status_path);
    if (!status_file) {
        return false;
    }
    std::string status;
    std::getline(status_file, status);
    // "active" == powered. "suspended" == runtime-PM asleep; do not wake it.
    return status == "active";
}

struct NvidiaReading {
    std::optional<double> temp;
    std::optional<double> usage;
    std::optional<double> vram_used;
    std::optional<double> vram_total;
};

// The Better Auto loop and every connected client (GET_GPU_TEMP, GET_GPU_USAGE,
// GET_GPU_VRAM) want the same nvidia-smi row, and the dashboard asks for all
// three at once every refresh. A reading younger than this is handed out again
// instead of spawning another nvidia-smi; it is shorter than the 2s refresh, so
// every poll still sees a fresh sample.
static constexpr auto kNvidiaReadingMaxAge = std::chrono::milliseconds(1500);
static std::mutex nvidia_reading_mutex;
static NvidiaReading nvidia_last_reading;
static std::chrono::steady_clock::time_point nvidia_last_reading_at;
static bool nvidia_have_reading = false;

// One nvidia-smi call for temperature (°C), utilisation (%) and VRAM (MiB).
// Fields it can't read stay nullopt.
static NvidiaReading query_nvidia_smi()
{
    NvidiaReading reading;

    // timeout guards the 2s control loop: a hung nvidia-smi (driver hiccup)
    // must not stall the MANUAL reassert / fan reapply and freeze the fans.
    FILE *pipe = popen(
        "timeout 3 nvidia-smi "
        "--query-gpu=temperature.gpu,utilization.gpu,memory.used,memory.total "
        "--format=csv,noheader,nounits 2>/dev/null", "r");
    if (!pipe) {
        return reading;
    }

    char line[128] = {0};
    bool have_line = fgets(line, sizeof(line), pipe) != nullptr;
    pclose(pipe);
    if (!have_line) {
        return reading;
    }

    // Expected: "73, 44, 46, 8151". Commas become spaces so one extractor
    // handles every field regardless of how many are present.
    std::string row(line);
    std::replace(row.begin(), row.end(), ',', ' ');
    std::istringstream iss(row);

    double value = 0.0;
    if (iss >> value) {
        reading.temp = value;
    }
    if (iss >> value) {
        reading.usage = value;
    }
    if (iss >> value) {
        reading.vram_used = value;
    }
    if (iss >> value) {
        reading.vram_total = value;
    }
    return reading;
}

// Query the NVIDIA GPU temperature, utilisation and VRAM. Returns nullopt for
// each field it can't read, and nothing at all while the dGPU is suspended:
// it is never woken just to be polled.
static void read_nvidia_gpu(std::optional<double> &temp_out, std::optional<double> &usage_out,
                            std::optional<double> *vram_used_out = nullptr,
                            std::optional<double> *vram_total_out = nullptr)
{
    probe_nvidia_gpu();
    if (!nvidia_smi_available || !nvidia_gpu_is_powered()) {
        return;
    }

    NvidiaReading reading;
    {
        // Held across the query so concurrent callers wait for the one
        // nvidia-smi already running rather than each starting their own.
        std::lock_guard<std::mutex> lock(nvidia_reading_mutex);
        const auto now = std::chrono::steady_clock::now();
        if (!nvidia_have_reading || now - nvidia_last_reading_at >= kNvidiaReadingMaxAge) {
            nvidia_last_reading = query_nvidia_smi();
            nvidia_last_reading_at = std::chrono::steady_clock::now();
            nvidia_have_reading = true;
        }
        reading = nvidia_last_reading;
    }

    if (reading.temp) {
        temp_out = reading.temp;
    }
    if (reading.usage) {
        usage_out = reading.usage;
    }
    if (vram_used_out != nullptr && reading.vram_used) {
        *vram_used_out = reading.vram_used;
    }
    if (vram_total_out != nullptr && reading.vram_total) {
        *vram_total_out = reading.vram_total;
    }
}

static ThermalSnapshot collect_snapshot()
{
    ThermalSnapshot snapshot;
    snapshot.cpu_temp_c = read_temperature_celsius(locate_cpu_temp_sensor());
    snapshot.gpu_temp_c = read_temperature_celsius(locate_gpu_temp_sensor());
    snapshot.cpu_usage_pct = read_cpu_usage_pct();
    snapshot.gpu_usage_pct = read_gpu_usage_pct();

    // On NVIDIA laptops the sysfs GPU probes find nothing useful: there is no
    // gpu_busy_percent (usage stays empty) and find_hwmon_temp_sensor hands
    // back a *fallback* sensor (nvme/coretemp), so gpu_temp_c is non-empty but
    // wrong. Whenever nvidia-smi has real readings, override both — not just
    // the empty slot — so the bogus sysfs temp fallback doesn't win.
    // On AMD boxes both sysfs values are real, so this block never runs.
    if (!snapshot.gpu_temp_c || !snapshot.gpu_usage_pct) {
        probe_nvidia_gpu();
        if (!nvidia_runtime_status_path.empty()) {
            // This is an NVIDIA box, so any sysfs GPU temp is a bogus fallback
            // (a non-GPU hwmon). Discard it and trust nvidia-smi exclusively.
            snapshot.gpu_temp_c.reset();
            snapshot.gpu_usage_pct.reset();

            std::optional<double> nv_temp;
            std::optional<double> nv_usage;
            read_nvidia_gpu(nv_temp, nv_usage);
            // If the dGPU is runtime-suspended both stay empty — correct: a
            // sleeping GPU contributes no heat, so fans idle on CPU alone.
            snapshot.gpu_temp_c = nv_temp;
            snapshot.gpu_usage_pct = nv_usage;
        }
    }
    return snapshot;
}

static int fan_max_for_index(size_t index)
{
    std::call_once(fan_max_once[index], [index]() {
        std::string hwmon_path = find_hwmon_directory("/sys/devices/platform/hp-wmi/hwmon");
        if (!hwmon_path.empty()) {
            std::string path = hwmon_path + "/fan" + std::to_string(index + 1) + "_max";
            std::ifstream file(path);
            if (file) {
                int value = 0;
                file >> value;
                if (!file.fail() && value > 0) {
                    fan_max_cache[index] = value;
                    return;
                }
            }
        }
        fan_max_cache[index] = kBetterAutoMaxFallback[index];
    });
    return fan_max_cache[index];
}

static int clamp_to_fan_limits(size_t index, int rpm)
{
    int max_rpm = fan_max_for_index(index);
    if (rpm < 0) {
        return 0;
    }
    return std::min(rpm, max_rpm);
}

static int level_from_thresholds(double value, const std::array<double, 7> &thresholds)
{
    int level = 1;
    for (double threshold : thresholds) {
        if (value >= threshold) {
            ++level;
        }
    }
    return std::clamp(level, 1, kBetterAutoSteps);
}

static int rpm_for_level_for_fan(int level, size_t fan_index)
{
    level = std::clamp(level, 1, kBetterAutoSteps);
    int max_rpm = fan_max_for_index(fan_index);
    if (kBetterAutoSteps <= 1) {
        return max_rpm;
    }
    // If the fan's reported maximum is at or below our quiet floor there is
    // nothing to interpolate, and the std::clamp(rpm, min, max) below would be
    // undefined behaviour with min > max. Return the hardware maximum.
    if (max_rpm <= kBetterAutoMinRpm) {
        return max_rpm;
    }

    double step = static_cast<double>(max_rpm - kBetterAutoMinRpm) / static_cast<double>(kBetterAutoSteps - 1);
    double value = static_cast<double>(kBetterAutoMinRpm) + static_cast<double>(level - 1) * step;
    int rpm = static_cast<int>(std::round(value));
    rpm = std::clamp(rpm, kBetterAutoMinRpm, max_rpm);
    return rpm;
}

static std::array<int, 2> rpm_for_level(int level)
{
    return {rpm_for_level_for_fan(level, 0), rpm_for_level_for_fan(level, 1)};
}

static int level_from_snapshot(const ThermalSnapshot &snapshot, int previous_level)
{
    // Levels 1-8 map to ~2000→max RPM. Thresholds define boundaries between consecutive levels.
    // Temp: <45°C=L1(silent), 45-54=L2, 54-62=L3, 62-68=L4, 68-73=L5, 73-78=L6, 78-83=L7, >83=L8(max)
    // Usage: low-usage background noise won't spin fans; only sustained load matters
    const std::array<double, 7> temp_thresholds = {45.0, 54.0, 62.0, 68.0, 73.0, 78.0, 83.0};
    const std::array<double, 7> usage_thresholds = {30.0, 45.0, 55.0, 65.0, 75.0, 85.0, 92.0};

    double hottest = 0.0;
    bool have_temp = false;
    if (snapshot.cpu_temp_c) {
        hottest = std::max(hottest, *snapshot.cpu_temp_c);
        have_temp = true;
    }
    if (snapshot.gpu_temp_c) {
        hottest = std::max(hottest, *snapshot.gpu_temp_c);
        have_temp = true;
    }

    int temp_level = have_temp ? level_from_thresholds(hottest, temp_thresholds) : previous_level;

    double usage_pct = 0.0;
    bool have_usage = false;
    if (snapshot.cpu_usage_pct) {
        usage_pct = std::max(usage_pct, *snapshot.cpu_usage_pct);
        have_usage = true;
    }
    if (snapshot.gpu_usage_pct) {
        usage_pct = std::max(usage_pct, *snapshot.gpu_usage_pct);
        have_usage = true;
    }

    int usage_level = have_usage ? level_from_thresholds(usage_pct, usage_thresholds) : 1;

    int target_level = std::max(temp_level, usage_level);
    target_level = std::clamp(target_level, 1, kBetterAutoSteps);

    if (target_level < previous_level) {
        // Drop at most one step per sample to avoid oscillations
        target_level = std::max(target_level, previous_level - 1);
    }

    return target_level;
}

static void stop_better_auto();
static std::string start_better_auto();
static void better_auto_worker();

// Restore applies fan 1 during startup. RestoreLate applies fan 2 from a
// background thread once the inter-fan gap has passed, and gives way to
// anything a client has done in the meantime. ClientPair is one half of a
// two-fan operation, whose generation and request number were taken when it arrived.
enum class FanSpeedSource { Client, ClientPair, BetterAuto, Watchdog, Restore, RestoreLate };
static std::string apply_fan_speed(const std::string &fan_num, const std::string &speed,
                                   FanSpeedSource source, int generation = 0, int request = 0);
static constexpr const char *kRestoreCancelled = "CANCELLED";
static constexpr const char *kManualEndedError = "ERROR: Manual fan mode is no longer active";
static constexpr const char *kTargetReplacedError = "ERROR: Replaced by a newer fan speed";

// --- Remembered fan profile --------------------------------------------------
//
// The profile the user picked is written to $STATE_DIRECTORY/fan.conf (systemd
// points that at /var/lib/victus-control) and applied again when the service
// starts, so a choice such as MAX survives a reboot instead of silently falling
// back to the default. One line: "<MODE> <fan1 rpm|-> <fan2 rpm|->".

static bool is_known_fan_mode(const std::string &mode)
{
    return mode == "AUTO" || mode == "BETTER_AUTO" || mode == "MANUAL" || mode == "MAX";
}

std::string format_fan_state(const SavedFanState &state)
{
    auto field = [](const std::optional<int> &rpm) {
        return rpm ? std::to_string(*rpm) : std::string("-");
    };
    return state.mode + " " + field(state.fan1_rpm) + " " + field(state.fan2_rpm) + "\n";
}

std::optional<SavedFanState> parse_fan_state(const std::string &text)
{
    std::istringstream stream(text);
    SavedFanState state;
    if (!(stream >> state.mode) || !is_known_fan_mode(state.mode)) {
        return std::nullopt;
    }

    // The speeds are optional, and a damaged one only costs that speed: the
    // mode is the part worth keeping.
    auto read_rpm = [&stream](std::optional<int> &out) {
        std::string token;
        int rpm = 0;
        if ((stream >> token) && parse_strict_int(token, &rpm) && rpm >= 0) {
            out = rpm;
        }
    };
    read_rpm(state.fan1_rpm);
    read_rpm(state.fan2_rpm);
    return state;
}

static std::string fan_state_file_path()
{
    const char *dir = std::getenv("STATE_DIRECTORY");
    if (dir == nullptr || *dir == '\0') {
        return "";
    }
    return std::string(dir) + "/fan.conf";
}

// Called with fan_apply_mutex held while the applied profile is stable.
static void save_fan_state()
{
    std::string path = fan_state_file_path();
    if (path.empty()) {
        return;
    }

    SavedFanState state;
    {
        std::lock_guard<std::mutex> lock(fan_state_mutex);
        state.mode = requested_mode;
        if (state.mode == "MANUAL") {
            if (fan_pair_profile_pending || !last_fan1_speed || !last_fan2_speed) {
                return;
            }
            state.fan1_rpm = last_fan1_speed;
            state.fan2_rpm = last_fan2_speed;
        }
    }

    // Replace the previous profile atomically once the complete line is written.
    std::string tmp_path = path + ".tmp";
    {
        std::ofstream file(tmp_path, std::ios::trunc);
        if (!file) {
            std::cerr << "Could not save the fan profile to " << tmp_path << ": "
                      << strerror(errno) << std::endl;
            return;
        }
        file << format_fan_state(state);
        file.close();
        if (!file) {
            std::cerr << "Could not finish saving fan profile to " << tmp_path << std::endl;
            std::remove(tmp_path.c_str());
            return;
        }
    }
    if (std::rename(tmp_path.c_str(), path.c_str()) != 0) {
        std::cerr << "Could not save the fan profile to " << path << ": "
                  << strerror(errno) << std::endl;
        std::remove(tmp_path.c_str());
    }
}


static bool encode_pwm_mode(const std::string &mode, std::string &encoded)
{
	if (mode == "AUTO") {
		encoded = "2";
		return true;
	}
	if (mode == "MANUAL") {
		encoded = "1";
		return true;
	}
	if (mode == "MAX") {
		encoded = "0";
		return true;
	}
	if (mode == "BETTER_AUTO") {
		encoded = "1";
		return true;
	}

	return false;
}

static int run_helper_command(const std::vector<std::string> &args)
{
	if (args.empty()) {
		errno = EINVAL;
		return -1;
	}

	std::vector<char *> argv;
	argv.reserve(args.size() + 1);
	for (const auto &arg : args) {
		argv.push_back(const_cast<char *>(arg.c_str()));
	}
	argv.push_back(nullptr);

	pid_t pid = fork();
	if (pid < 0) {
		return -1;
	}

	if (pid == 0) {
		execv(args.front().c_str(), argv.data());
		_exit(127);
	}

	int status = 0;
	while (waitpid(pid, &status, 0) < 0) {
		if (errno != EINTR) {
			return -1;
		}
	}

	return status;
}

static std::string apply_fan_mode_with_sudo(const std::string &mode)
{
	std::string encoded_mode;
	if (!encode_pwm_mode(mode, encoded_mode)) {
		return "ERROR: Invalid fan mode";
	}
	(void)encoded_mode;

	int result = run_helper_command({kSudoPath, kFanModeHelperPath, mode});

	if (result == 0) {
		return "OK";
	}

	if (result == -1) {
		std::cerr << "set-fan-mode.sh invocation failed: " << strerror(errno) << std::endl;
		return "ERROR: Unable to set fan mode";
	}

	if (WIFEXITED(result)) {
		std::cerr << "set-fan-mode.sh failed with exit code: " << WEXITSTATUS(result) << std::endl;
	} else {
		std::cerr << "set-fan-mode.sh terminated abnormally when setting mode " << mode << std::endl;
	}

	return "ERROR: Unable to set fan mode";
}

static std::string write_hw_fan_mode(const std::string &mode)
{
	std::string hwmon_path = find_hwmon_directory("/sys/devices/platform/hp-wmi/hwmon");

	if (!hwmon_path.empty())
	{
		bool use_sudo = fan_mode_requires_root.load(std::memory_order_acquire);
		std::string encoded_mode;
		if (!encode_pwm_mode(mode, encoded_mode)) {
			return "ERROR: Invalid fan mode: " + mode;
		}

		if (!use_sudo) {
			std::string control_path = hwmon_path + "/pwm1_enable";
			errno = 0;
			std::ofstream fan_ctrl(control_path);

			if (fan_ctrl) {
				fan_ctrl << encoded_mode;
				fan_ctrl.flush();
				if (!fan_ctrl.fail()) {
					return "OK";
				}

				int write_errno = errno;
				std::cerr << "Failed to write fan mode via sysfs: " << strerror(write_errno) << std::endl;
				if (write_errno != EACCES && write_errno != EPERM) {
					return "ERROR: Failed to write fan mode";
				}
				fan_mode_requires_root.store(true, std::memory_order_release);
				use_sudo = true;
			} else {
				int open_errno = errno;
				std::cerr << "Failed to open fan mode control (" << control_path << "): " << strerror(open_errno) << std::endl;
				if (open_errno != EACCES && open_errno != EPERM) {
					return "ERROR: Unable to set fan mode";
				}
				fan_mode_requires_root.store(true, std::memory_order_release);
				use_sudo = true;
			}
		}

		if (use_sudo) {
			return apply_fan_mode_with_sudo(mode);
		}

		return "ERROR: Unable to set fan mode";
	}

	return "ERROR: Hwmon directory not found";
}

static void better_auto_worker()
{
    std::cout << "better-auto: control loop started" << std::endl;
    int current_level = 1;
    int sensor_level = 1;
    auto last_apply = std::chrono::steady_clock::time_point::min();
    better_auto_last_manual_assert = std::chrono::steady_clock::time_point::min();
    auto cooldown_until = std::chrono::steady_clock::time_point::min();
    int cooldown_level = 0;

    while (better_auto_running.load(std::memory_order_acquire)) {
        ThermalSnapshot snapshot = collect_snapshot();
        sensor_level = level_from_snapshot(snapshot, sensor_level);
        int target_level = sensor_level;
        auto now = std::chrono::steady_clock::now();

        // Log the snapshot only when the computed level changes, to keep the
        // journal quiet during steady state instead of a line every 2s.
        static int last_logged_level = -1;
        if (sensor_level != last_logged_level) {
            std::cout << "better-auto: cpu_temp="
                      << (snapshot.cpu_temp_c ? std::to_string(static_cast<int>(*snapshot.cpu_temp_c)) : "n/a")
                      << " gpu_temp="
                      << (snapshot.gpu_temp_c ? std::to_string(static_cast<int>(*snapshot.gpu_temp_c)) : "n/a")
                      << " cpu_use="
                      << (snapshot.cpu_usage_pct ? std::to_string(static_cast<int>(*snapshot.cpu_usage_pct)) : "n/a")
                      << " gpu_use="
                      << (snapshot.gpu_usage_pct ? std::to_string(static_cast<int>(*snapshot.gpu_usage_pct)) : "n/a")
                      << " level=" << sensor_level << std::endl;
            last_logged_level = sensor_level;
        }

        if (cooldown_level > 0 && now >= cooldown_until) {
            cooldown_level = 0;
            cooldown_until = std::chrono::steady_clock::time_point::min();
        }

        if (cooldown_level > 0 && target_level < cooldown_level) {
            target_level = cooldown_level;
        }

        bool need_mode_refresh = (better_auto_last_manual_assert == std::chrono::steady_clock::time_point::min()) ||
                                 (now - better_auto_last_manual_assert >= std::chrono::seconds(80));
        if (need_mode_refresh) {
            std::lock_guard<std::mutex> lock(fan_apply_mutex);
            if (!better_auto_running.load(std::memory_order_acquire)) {
                break;
            }
            auto refresh_result = write_hw_fan_mode("MANUAL");
            if (refresh_result != "OK") {
                std::cerr << "better-auto: failed to keep manual mode active: " << refresh_result << std::endl;
            }
            better_auto_last_manual_assert = now;
        }

        if (target_level < current_level) {
            target_level = std::max(target_level, current_level - 1);
        }

        bool need_apply = (target_level != current_level) ||
                          (last_apply == std::chrono::steady_clock::time_point::min()) ||
                          (now - last_apply >= kBetterAutoReapply);

        if (need_apply) {
            auto rpms = rpm_for_level(target_level);
            std::string rpm_str_fan1 = std::to_string(rpms[0]);
            std::string rpm_str_fan2 = std::to_string(rpms[1]);

            auto result1 = apply_fan_speed("1", rpm_str_fan1, FanSpeedSource::BetterAuto);
            if (result1 != "OK") {
                std::cerr << "better-auto: failed to set fan 1 speed: " << result1 << std::endl;
            }

            const int gap_seconds = static_cast<int>(kFanApplyGap.count());
            for (int i = 0; i < gap_seconds; ++i) {
                if (!better_auto_running.load(std::memory_order_acquire)) {
                    break;
                }
                std::this_thread::sleep_for(std::chrono::seconds(1));
            }

            if (!better_auto_running.load(std::memory_order_acquire)) {
                break;
            }

            auto result2 = apply_fan_speed("2", rpm_str_fan2, FanSpeedSource::BetterAuto);
            if (result2 != "OK") {
                std::cerr << "better-auto: failed to set fan 2 speed: " << result2 << std::endl;
            }

            current_level = target_level;
            last_apply = now;
        }

        // Cooldown grace: once the machine has recently run hot, hold a modest
        // floor (kBetterAutoCooldownLevel) for a short window so a brief temp
        // dip doesn't drop the fans only to re-spin seconds later. The floor is
        // fixed at the trigger level and the window is refreshed only while the
        // sensor is still hot — it must NOT ratchet up to the running peak or
        // re-arm forever, or the fans stay pinned high through the whole
        // session and never idle back down.
        if (sensor_level >= kBetterAutoCooldownLevel) {
            cooldown_level = kBetterAutoCooldownLevel;
            cooldown_until = now + kBetterAutoCooldown;
        }

        const int tick_seconds = static_cast<int>(kBetterAutoTick.count());
        for (int i = 0; i < tick_seconds; ++i) {
            if (!better_auto_running.load(std::memory_order_acquire)) {
                break;
            }
            std::this_thread::sleep_for(std::chrono::seconds(1));
        }
    }

    std::cout << "better-auto: control loop stopped" << std::endl;
}

static void stop_better_auto()
{
    if (better_auto_running.exchange(false, std::memory_order_acq_rel)) {
        if (better_auto_thread.joinable()) {
            better_auto_thread.join();
        }
    } else if (better_auto_thread.joinable()) {
        better_auto_thread.join();
    }
    better_auto_thread = std::thread();
}

static std::string start_better_auto()
{
    auto result = write_hw_fan_mode("MANUAL");
    if (result != "OK") {
        return result;
    }

    {
        std::lock_guard<std::mutex> lock(cpu_usage_mutex);
        previous_cpu_times.reset();
    }

    better_auto_running.store(true, std::memory_order_release);
    try {
        better_auto_thread = std::thread(better_auto_worker);
    } catch (const std::exception &ex) {
        better_auto_running.store(false, std::memory_order_release);
        std::cerr << "better-auto: failed to start worker thread: " << ex.what() << std::endl;
        return "ERROR: Unable to start better auto control thread";
    } catch (...) {
        better_auto_running.store(false, std::memory_order_release);
        std::cerr << "better-auto: failed to start worker thread (unknown error)" << std::endl;
        return "ERROR: Unable to start better auto control thread";
    }

    return "OK";
}

static void reapply_fan_settings(int generation)
{
    std::optional<int> fan1_speed;
    std::optional<int> fan2_speed;
    {
        std::lock_guard<std::mutex> lock(fan_state_mutex);
        fan1_speed = last_fan1_speed;
        fan2_speed = last_fan2_speed;
    }

    if (fan1_speed) {
        auto result = apply_fan_speed("1", std::to_string(*fan1_speed),
                                      FanSpeedSource::Watchdog, generation);
        if (result != "OK") {
            std::cerr << "Failed to reapply fan 1 speed: " << result << std::endl;
        }
    }
    if (fan2_speed) {
        auto result = apply_fan_speed("2", std::to_string(*fan2_speed),
                                      FanSpeedSource::Watchdog, generation);
        if (result != "OK") {
            std::cerr << "Failed to reapply fan 2 speed: " << result << std::endl;
        }
    }
}

// The firmware can revert a manually selected mode after 90 seconds.
// Returns the generation that a later mode change will move past.
static int start_fan_watchdog(const std::string &mode)
{
    int generation = ++fan_thread_generation;
    if (mode == "AUTO" || mode == "BETTER_AUTO") {
        return generation;
    }

    std::thread([mode, generation]() {
        while (fan_thread_generation == generation) {
            for (int i = 0; i < kFanWatchdogInterval.count(); ++i) {
                if (fan_thread_generation != generation) return;
                std::this_thread::sleep_for(std::chrono::seconds(1));
            }

            {
                std::lock_guard<std::mutex> lock(fan_apply_mutex);
                if (fan_thread_generation != generation) return;
                auto result = write_hw_fan_mode(mode);
                if (result != "OK") {
                    std::cerr << "Fan watchdog could not assert " << mode << ": " << result << std::endl;
                }
            }
            if (mode == "MANUAL") {
                reapply_fan_settings(generation);
            }
        }
    }).detach();
    return generation;
}

std::string get_fan_mode()
{
	{
		std::lock_guard<std::mutex> lock(fan_state_mutex);
		if (requested_mode == "BETTER_AUTO") {
			return requested_mode;
		}
	}

	std::string hwmon_path = find_hwmon_directory("/sys/devices/platform/hp-wmi/hwmon");

	if (!hwmon_path.empty())
	{
		std::string pwm_path = hwmon_path + "/pwm1_enable";
		std::ifstream fan_ctrl(pwm_path);

		if (fan_ctrl)
		{
			std::stringstream buffer;
			buffer << fan_ctrl.rdbuf();
			std::string fan_mode = buffer.str();

			fan_mode.erase(fan_mode.find_last_not_of(" \n\r\t") + 1);

			if (fan_mode == "2")
				return "AUTO";
			else if (fan_mode == "1")
				return "MANUAL";
			else if (fan_mode == "0")
				return "MAX";
			else
				return "ERROR: Unknown fan mode " + fan_mode;
		}
		else
		{
			std::cerr << "Failed to open fan control file. Error: " << strerror(errno) << std::endl;
			return "ERROR: Unable to read fan mode";
		}
	}
	else
	{
		std::cerr << "Hwmon directory not found" << std::endl;
		return "ERROR: Hwmon directory not found";
	}
}

// Switches profile. `persist` is false for the modes the service picks for
// itself at start-up, which must not overwrite what the user last chose.
// `generation` receives the one this change started.
static std::string apply_fan_mode(const std::string &mode, bool persist, int *generation = nullptr)
{
    if (fan_control_disabled()) {
        return kFanControlDisabledError;
    }
    // MANUAL and Better Auto both steer the fans through fan*_target; without
    // those files they would switch the driver to manual and then have nothing
    // to write, so refuse them up front instead of half-applying.
    if ((mode == "MANUAL" || mode == "BETTER_AUTO") && !fan_targets_supported()) {
        return kFanTargetsUnsupportedError;
    }

    if (!is_known_fan_mode(mode)) {
        return "ERROR: Invalid fan mode: " + mode;
    }
    std::lock_guard<std::mutex> change_lock(mode_change_mutex);
    std::unique_lock<std::mutex> apply_lock(fan_apply_mutex);
    if (fan_controller_stopping) {
        return "ERROR: Fan controller is stopping";
    }

    const bool start_loop = mode == "BETTER_AUTO" && !better_auto_running.load(std::memory_order_acquire);
    auto result = start_loop ? start_better_auto() : write_hw_fan_mode(mode);
    if (result == "OK") {
        // Retire the old loop only when the replacement was written. The
        // worker checks this flag under the same lock before touching hwmon.
        if (mode != "BETTER_AUTO") {
            better_auto_running.store(false, std::memory_order_release);
        }
        bool still_manual = false;
        {
            std::lock_guard<std::mutex> lock(fan_state_mutex);
            still_manual = mode == "MANUAL" && requested_mode == "MANUAL";
            if (mode != requested_mode) {
                last_fan1_speed.reset();
                last_fan2_speed.reset();
                fan_pair_waiting = 0;
                fan_pair_profile_pending = false;
            }
            requested_mode = mode;
        }
        if (persist) {
            save_fan_state();
            // Choosing MANUAL again keeps its targets, so it must not cancel
            // the one that is still waiting for the inter-fan gap either.
            if (!still_manual) {
                start_fan_watchdog(mode);
            }
        }
        if (generation != nullptr) {
            *generation = fan_thread_generation;
        }
        fan_apply_changed.notify_all();
        if (mode != "BETTER_AUTO") {
            apply_lock.unlock();
            stop_better_auto();
        }
    }
    return result;
}

std::string set_fan_mode(const std::string &mode)
{
    return apply_fan_mode(mode, true);
}

static bool fall_back_to_firmware()
{
    auto result = restore_firmware_fan_control();
    if (result != "OK") {
        std::cerr << "Could not hand fans back to firmware: " << result << std::endl;
        return false;
    }
    return true;
}

// After a target could not be set: MANUAL that has no working target for both
// fans is worse than the firmware curve. Does nothing once a client has moved
// on, or while an earlier operation is still going to complete it.
static bool leave_incomplete_manual(int generation)
{
    std::lock_guard<std::mutex> change_lock(mode_change_mutex);
    std::lock_guard<std::mutex> apply_lock(fan_apply_mutex);
    {
        std::lock_guard<std::mutex> lock(fan_state_mutex);
        const bool completing = fan_pair_waiting != 0 && fan_pair_waiting_generation == generation;
        if (fan_thread_generation != generation || requested_mode != "MANUAL" ||
            completing || (last_fan1_speed && last_fan2_speed)) {
            return false;
        }
    }
    return fall_back_to_firmware();
}

static void finish_fan_pair(int request, const std::string &result)
{
    std::lock_guard<std::mutex> lock(fan_state_mutex);
    if (request == fan_pair_request) {
        fan_pair_result = result;
    }
}

static std::string fan_pair_failed(int request, std::string result, int generation)
{
    std::cerr << "Could not set both fans: " << result << std::endl;
    if (leave_incomplete_manual(generation)) {
        result += ", so the firmware runs the fans";
    }
    finish_fan_pair(request, result);
    return result;
}

static void finish_fan_pairs(std::stop_token stop)
{
    while (!stop.stop_requested()) {
        std::unique_lock<std::mutex> lock(fan_state_mutex);
        if (!fan_pair_ready.wait(lock, stop, [] { return next_fan_pair_target.has_value(); }) ||
            stop.stop_requested()) {
            return;
        }
        auto target = std::exchange(next_fan_pair_target, std::nullopt);
        lock.unlock();

        auto result = apply_fan_speed("2", target->speed, FanSpeedSource::ClientPair,
                                      target->generation, target->request);
        {
            std::lock_guard<std::mutex> state_lock(fan_state_mutex);
            if (fan_pair_waiting == target->request) {
                fan_pair_waiting = 0;
            }
        }
        if (result == "OK") {
            finish_fan_pair(target->request, result);
        } else if (result == kManualEndedError || result == kTargetReplacedError) {
            finish_fan_pair(target->request, "CANCELLED");
        } else {
            fan_pair_failed(target->request, result, target->generation);
        }
    }
}

static std::string start_fan_pair(const std::string &fan1_speed, const std::string &fan2_speed,
                                  int generation)
{
    int request = 0;
    try {
        std::lock_guard<std::mutex> lock(fan_state_mutex);
        // A mode switch can occur between applying MANUAL and starting its
        // pair. An obsolete submission must not become the latest result.
        if (fan_controller_stopping || requested_mode != "MANUAL" || generation != fan_thread_generation)
            return kManualEndedError;
        if (!fan_pair_worker.joinable()) {
            fan_pair_worker = std::jthread(finish_fan_pairs);
        }
        request = ++fan_request_count;
        fan_pair_request = request;
        fan_pair_result = "PENDING";
    } catch (const std::system_error &error) {
        std::cerr << "Could not start fan controller worker: " << error.what() << std::endl;
        leave_incomplete_manual(generation);
        return "ERROR: Unable to start fan controller worker";
    }

    auto result = apply_fan_speed("1", fan1_speed, FanSpeedSource::ClientPair, generation, request);
    if (result == kManualEndedError) {
        finish_fan_pair(request, "CANCELLED");
        return result;
    }
    // A newer fan 1 target says nothing about fan 2, which checks for itself.
    if (result != "OK" && result != kTargetReplacedError) {
        return fan_pair_failed(request, result, generation);
    }

    // Fan 2 was reserved under the apply lock when fan 1 was accepted.
    {
        std::lock_guard<std::mutex> lock(fan_state_mutex);
        if (fan_pair_waiting == request && generation == fan_thread_generation) {
            next_fan_pair_target = FanPairTarget{fan2_speed, generation, request};
            fan_pair_ready.notify_one();
        } else if (fan_pair_request == request) {
            fan_pair_result = "CANCELLED";
        }
    }
    return "OK";
}

// Both are checked before anything is written.
static bool valid_fan_speeds(const std::string &fan1_speed, const std::string &fan2_speed)
{
    int rpm = 0;
    return parse_strict_int(fan1_speed, &rpm) && rpm >= 0 &&
           parse_strict_int(fan2_speed, &rpm) && rpm >= 0;
}

std::string set_fan_speeds(const std::string &fan1_speed, const std::string &fan2_speed)
{
    int generation = fan_thread_generation;
    if (fan_control_disabled()) {
        return kFanControlDisabledError;
    }
    if (!fan_targets_supported()) {
        return kFanTargetsUnsupportedError;
    }
    if (!valid_fan_speeds(fan1_speed, fan2_speed)) {
        return "ERROR: Invalid fan speed";
    }
    {
        std::lock_guard<std::mutex> lock(fan_state_mutex);
        if (requested_mode != "MANUAL") {
            return kManualEndedError;
        }
    }
    return start_fan_pair(fan1_speed, fan2_speed, generation);
}

std::string set_manual_fan_mode(const std::string &fan1_speed, const std::string &fan2_speed)
{
    if (!valid_fan_speeds(fan1_speed, fan2_speed)) {
        return "ERROR: Invalid fan speed";
    }
    int generation = 0;
    auto result = apply_fan_mode("MANUAL", true, &generation);
    return result == "OK" ? start_fan_pair(fan1_speed, fan2_speed, generation) : result;
}

std::string get_fan_speeds_result()
{
    std::lock_guard<std::mutex> lock(fan_state_mutex);
    return fan_pair_result;
}

// Second half of a MANUAL restore, run off the startup path. A client that
// switched mode or set fan 2 itself in the meantime wins: nothing is written
// over its choice, and no fallback undoes it.
static void finish_manual_restore(int fan2_rpm, int generation)
{
    auto result = apply_fan_speed("2", std::to_string(fan2_rpm),
                                  FanSpeedSource::RestoreLate, generation);
    if (result == "OK") {
        std::cout << "Restored saved fan profile: MANUAL" << std::endl;
        return;
    }
    if (result == kRestoreCancelled) {
        std::cout << "Saved MANUAL restore superseded by a client" << std::endl;
        return;
    }

    std::cerr << "Could not restore saved MANUAL fan 2 target: " << result << std::endl;
    leave_incomplete_manual(generation);
}

bool restore_saved_fan_mode()
{
    std::string path = fan_state_file_path();
    if (path.empty() || fan_control_disabled()) {
        return false;
    }

    std::ifstream file(path);
    if (!file) {
        return false;
    }
    std::string line;
    std::getline(file, line);
    auto saved = parse_fan_state(line);
    if (!saved) {
        std::cerr << "Ignoring unreadable fan profile in " << path << std::endl;
        return false;
    }

    const std::string &mode = saved->mode;
    if ((mode == "MANUAL" || mode == "BETTER_AUTO") && !fan_targets_supported()) {
        std::cerr << "Saved fan profile " << mode
                  << " needs fan speed targets this board does not expose; ignoring it." << std::endl;
        return false;
    }
    if (mode == "MANUAL" && (!saved->fan1_rpm || !saved->fan2_rpm)) {
        std::cerr << "Ignoring incomplete saved MANUAL profile; using firmware AUTO." << std::endl;
        return fall_back_to_firmware();
    }

    auto result = apply_fan_mode(mode, false);
    if (result != "OK") {
        std::cerr << "Could not restore saved fan profile " << mode << ": " << result << std::endl;
        return mode == "MANUAL" && fall_back_to_firmware();
    }

    if (mode == "MANUAL") {
        result = apply_fan_speed("1", std::to_string(*saved->fan1_rpm), FanSpeedSource::Restore);
        if (result != "OK") {
            std::cerr << "Could not restore saved MANUAL fan 1 target: " << result << std::endl;
            return fall_back_to_firmware();
        }

        // Fan 2 has to wait out the inter-fan gap (10 s). Doing that here
        // would keep the socket closed, so every client opened at boot would
        // hang until it passed. Finish it in the background instead.
        int generation = start_fan_watchdog(mode);
        std::thread(finish_manual_restore, *saved->fan2_rpm, generation).detach();
        std::cout << "Restoring saved fan profile: MANUAL (fan 2 follows after the inter-fan gap)"
                  << std::endl;
        return true;
    }

    start_fan_watchdog(mode);
    std::cout << "Restored saved fan profile: " << mode << std::endl;
    return true;
}

std::string get_fan_target_support()
{
    if (fan_control_disabled()) {
        return "DISABLED";
    }
    return fan_target_support_in(find_hwmon_directory("/sys/devices/platform/hp-wmi/hwmon"));
}

std::string restore_firmware_fan_control()
{
    // Called at startup or during Manual recovery under the apply lock.
    stop_better_auto();

    auto result = write_hw_fan_mode("AUTO");
    if (result == "OK") {
        fan_thread_generation++;
        std::lock_guard<std::mutex> lock(fan_state_mutex);
        requested_mode = "AUTO";
        last_fan1_speed.reset();
        last_fan2_speed.reset();
        fan_pair_waiting = 0;
        fan_pair_profile_pending = false;
        fan_apply_changed.notify_all();
    }
    return result;
}

std::string ensure_better_auto_mode()
{
    bool needs_force = false;
    {
        std::lock_guard<std::mutex> lock(fan_state_mutex);
        if (requested_mode != "BETTER_AUTO") {
            needs_force = true;
        } else if (!better_auto_running.load(std::memory_order_acquire)) {
            needs_force = true;
        }
    }

    if (!needs_force) {
        return "OK";
    }

    std::cout << "Enforcing BETTER_AUTO mode" << std::endl;
    return apply_fan_mode("BETTER_AUTO", false);
}

void shutdown_fan_controller()
{
    // Same lock as a mode change: a background restore that is falling back
    // to the firmware touches the Better Auto thread too.
    {
        std::lock_guard<std::mutex> change_lock(mode_change_mutex);
        bool incomplete_manual = false;
        {
            std::lock_guard<std::mutex> apply_lock(fan_apply_mutex);
            std::lock_guard<std::mutex> state_lock(fan_state_mutex);
            fan_controller_stopping = true;
            incomplete_manual = requested_mode == "MANUAL" &&
                                (fan_pair_profile_pending || !last_fan1_speed || !last_fan2_speed);
            fan_thread_generation++;
            better_auto_running = false;
            fan_pair_worker.request_stop();
            fan_apply_changed.notify_all();
        }
        stop_better_auto();
        if (incomplete_manual) {
            std::lock_guard<std::mutex> apply_lock(fan_apply_mutex);
            fall_back_to_firmware();
        }
    }
    // A worker that was handling a failure can acquire the mode lock to exit.
    if (fan_pair_worker.joinable()) {
        fan_pair_worker.join();
    }
}

std::string get_fan_speed(const std::string &fan_num)
{
	auto fan_index = fan_index_from_string(fan_num);
	if (!fan_index) {
		return "ERROR: Invalid fan number";
	}

	std::string hwmon_path = find_hwmon_directory("/sys/devices/platform/hp-wmi/hwmon");

	if (!hwmon_path.empty())
	{
		std::string fan_path =
		    hwmon_path + "/fan" + std::to_string(*fan_index + 1) + "_input";
		std::ifstream fan_file(fan_path);

		if (fan_file)
		{
			std::stringstream buffer;
			buffer << fan_file.rdbuf();

			std::string fan_speed = buffer.str();

			fan_speed.erase(fan_speed.find_last_not_of(" \n\r\t") + 1);

			return fan_speed;
		}
		else
		{
			std::cerr << "Failed to open fan speed file. Error: " << strerror(errno) << std::endl;
			return "ERROR: Unable to read fan speed";
		}
	}
	else
	{
		std::cerr << "Hwmon directory not found" << std::endl;
		return "ERROR: Hwmon directory not found";
	}
}

std::string get_fan_max_speed(const std::string &fan_num)
{
	auto fan_index = fan_index_from_string(fan_num);
	if (!fan_index) {
		return "ERROR: Invalid fan number";
	}

	return std::to_string(fan_max_for_index(*fan_index));
}

std::string get_cpu_temperature()
{
	auto cpu_temp = read_temperature_celsius(locate_cpu_temp_sensor());
	if (!cpu_temp) {
		return "ERROR: CPU temperature unavailable";
	}

	return std::to_string(static_cast<int>(std::lround(*cpu_temp)));
}

std::string get_gpu_usage()
{
	probe_nvidia_gpu();
	if (nvidia_runtime_status_path.empty()) {
		return "ERROR: No NVIDIA GPU";
	}

	std::optional<double> temp, usage;
	read_nvidia_gpu(temp, usage);
	if (!usage) {
		// Runtime-suspended: idle rather than an error, matching GET_GPU_TEMP.
		return "IDLE";
	}
	return std::to_string(static_cast<int>(std::lround(*usage)));
}

std::string get_gpu_vram()
{
	probe_nvidia_gpu();
	if (nvidia_runtime_status_path.empty()) {
		return "ERROR: No NVIDIA GPU";
	}

	std::optional<double> temp, usage, used, total;
	read_nvidia_gpu(temp, usage, &used, &total);
	if (!used || !total || *total <= 0.0) {
		return "IDLE";
	}

	// "used total" in MiB; the caller decides how to present it.
	return std::to_string(static_cast<int>(std::lround(*used))) + " " +
	       std::to_string(static_cast<int>(std::lround(*total)));
}

std::string get_gpu_temperature()
{
	// Prefer a real sysfs GPU sensor (amdgpu); on NVIDIA boxes that probe only
	// yields a bogus fallback, so query nvidia-smi when the dGPU is awake.
	std::optional<double> gpu_temp;

	probe_nvidia_gpu();
	if (!nvidia_runtime_status_path.empty()) {
		std::optional<double> nv_temp;
		std::optional<double> nv_usage;
		read_nvidia_gpu(nv_temp, nv_usage);
		if (nv_temp) {
			gpu_temp = nv_temp;
		} else {
			// dGPU runtime-suspended: no reading, not an error.
			return "IDLE";
		}
	} else {
		gpu_temp = read_temperature_celsius(locate_gpu_temp_sensor());
	}

	if (!gpu_temp) {
		return "ERROR: GPU temperature unavailable";
	}

	return std::to_string(static_cast<int>(std::lround(*gpu_temp)));
}

// Called with fan_apply_mutex and fan_state_mutex held. Reserve the second
// target atomically with acceptance of the first, not in its caller after
// releasing the apply lock. A newer accepted fan-2 target still wins.
static void reserve_fan_pair(int generation, int request)
{
    if (request < fan_accepted_request[1])
        return;
    fan_accepted_request[1] = request;
    fan_pair_waiting = request;
    fan_pair_waiting_generation = generation;
    fan_pair_profile_pending = true;
    fan_apply_changed.notify_all();
}

static std::string apply_fan_speed(const std::string &fan_num, const std::string &speed,
                                   FanSpeedSource source, int generation, int request)
{
    if (fan_control_disabled()) {
        return kFanControlDisabledError;
    }
    if (!fan_targets_supported()) {
        return kFanTargetsUnsupportedError;
    }

    auto fan_index = fan_index_from_string(fan_num);
    if (!fan_index) {
        return "ERROR: Invalid fan number";
    }

    int parsed_speed = 0;
    if (!parse_strict_int(speed, &parsed_speed) || parsed_speed < 0) {
        return "ERROR: Invalid fan speed";
    }

    size_t index = *fan_index;
    int clamped_speed = clamp_to_fan_limits(index, parsed_speed);
    if (clamped_speed != parsed_speed) {
        std::cout << "set_fan_speed: clamped fan " << fan_num << " target from " << parsed_speed << " to " << clamped_speed << std::endl;
    }
    if (source == FanSpeedSource::Client) {
        generation = fan_thread_generation.load();
        request = ++fan_request_count;
    }
    const bool from_client = source == FanSpeedSource::Client || source == FanSpeedSource::ClientPair;
    auto replaced = [&] { return from_client && request < fan_accepted_request[index]; };
    std::unique_lock<std::mutex> apply_lock(fan_apply_mutex);
    auto session_active = [&] {
        if (fan_controller_stopping)
            return false;
        if (source == FanSpeedSource::BetterAuto)
            return better_auto_running.load(std::memory_order_acquire);
        return source == FanSpeedSource::Restore || generation == fan_thread_generation;
    };
    while (index == 1 && fan_last_apply[0] != std::chrono::steady_clock::time_point::min() &&
           session_active() && !replaced()) {
        auto ready_at = fan_last_apply[0] + kFanApplyGap;
        if (std::chrono::steady_clock::now() >= ready_at) {
            break;
        }
        fan_apply_changed.wait_until(apply_lock, ready_at);
    }

    if (source == FanSpeedSource::BetterAuto && !session_active()) {
        return "OK";
    }
    if (fan_controller_stopping) {
        return kManualEndedError;
    }
    if (from_client || source == FanSpeedSource::Watchdog ||
        source == FanSpeedSource::RestoreLate) {
        std::lock_guard<std::mutex> lock(fan_state_mutex);
        if (requested_mode != "MANUAL" || generation != fan_thread_generation) {
            if (source == FanSpeedSource::Watchdog) return "OK";
            if (source == FanSpeedSource::RestoreLate) return kRestoreCancelled;
            return kManualEndedError;
        }
        if (replaced()) {
            // A newer standalone fan-1 command need not supersede fan 2.
            if (source == FanSpeedSource::ClientPair && index == 0)
                reserve_fan_pair(generation, request);
            return kTargetReplacedError;
        }
        if (source == FanSpeedSource::RestoreLate &&
            (index == 0 ? last_fan1_speed : last_fan2_speed)) {
            // A client set this fan while the restore waited; keep its value.
            return kRestoreCancelled;
        }
        if (source == FanSpeedSource::Watchdog) {
            // A client may have changed the target while the watchdog waited.
            const auto &applied = index == 0 ? last_fan1_speed : last_fan2_speed;
            if (!applied || *applied != clamped_speed) {
                return "OK";
            }
        }
    }

    int result = run_helper_command({kSudoPath, kFanSpeedHelperPath, fan_num, std::to_string(clamped_speed)});
    fan_last_apply[index] = std::chrono::steady_clock::now();
    if (result == 0) {
        if (from_client || source == FanSpeedSource::Restore ||
            source == FanSpeedSource::RestoreLate) {
            {
                std::lock_guard<std::mutex> lock(fan_state_mutex);
                (index == 0 ? last_fan1_speed : last_fan2_speed) = clamped_speed;
                if (from_client) {
                    fan_accepted_request[index] = std::max(fan_accepted_request[index].load(), request);
                    if (source == FanSpeedSource::ClientPair && index == 0) {
                        reserve_fan_pair(generation, request);
                    } else if (index == 1) {
                        // A successful fan-2 write completes or explicitly
                        // supersedes the outstanding target, before saving.
                        if (request >= fan_pair_waiting)
                            fan_pair_waiting = 0;
                        fan_pair_profile_pending = false;
                        fan_apply_changed.notify_all();
                    }
                }
            }
            // Half of a two-fan operation is not a profile yet.
            if (source == FanSpeedSource::Client ||
                (source == FanSpeedSource::ClientPair && index == 1)) {
                save_fan_state();
            }
        }
        return "OK";
    }
    apply_lock.unlock();

    if (result == -1) {
        std::cerr << "Failed to execute set-fan-speed.sh for fan " << fan_num
                  << ": " << strerror(errno) << std::endl;
        return "ERROR: Failed to set fan speed";
    }

    if (WIFEXITED(result)) {
        std::cerr << "Failed to execute set-fan-speed.sh for fan " << fan_num
                  << ". Exit code: " << WEXITSTATUS(result) << std::endl;
    } else {
        std::cerr << "set-fan-speed.sh terminated abnormally for fan "
                  << fan_num << std::endl;
    }

    return "ERROR: Failed to set fan speed";
}

std::string set_fan_speed(const std::string &fan_num, const std::string &speed)
{
    return apply_fan_speed(fan_num, speed, FanSpeedSource::Client);
}

std::string get_manual_fan_target()
{
    std::lock_guard<std::mutex> lock(fan_state_mutex);
    if (requested_mode != "MANUAL" || !last_fan1_speed) {
        return "ERROR: No active manual target";
    }
    return std::to_string(*last_fan1_speed);
}
