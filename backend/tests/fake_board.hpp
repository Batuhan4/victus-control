#pragma once

// A temporary directory standing in for the hp-wmi hwmon device, for tests that
// run the real fan controller. Link with -Wl,--wrap=execv.

#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <string>
#include <unistd.h>

namespace fs = std::filesystem;
static fs::path board;
static int rejected_fan = 0;

std::string find_hwmon_directory(const std::string &)
{
    return board.string();
}

// The real controller forks before it invokes the RPM helper. Model the
// helper's PWM and target writes on a temporary board instead of using sudo.
extern "C" int __real_execv(const char *, char *const []);
extern "C" int __wrap_execv(const char *path, char *const args[])
{
    if (std::strcmp(path, "/usr/bin/sudo") != 0 ||
        std::strcmp(args[1], "/usr/bin/set-fan-speed.sh") != 0) {
        return __real_execv(path, args);
    }

    int mode = open((board / "pwm1_enable").c_str(), O_WRONLY | O_TRUNC);
    if (mode < 0 || write(mode, "1", 1) != 1) _exit(1);
    close(mode);
    if (args[2][0] - '0' == rejected_fan) _exit(1);

    int target = open((board / ("fan" + std::string(args[2]) + "_target")).c_str(),
                      O_WRONLY | O_TRUNC);
    size_t length = std::strlen(args[3]);
    if (target < 0 || write(target, args[3], length) != static_cast<ssize_t>(length)) _exit(1);
    close(target);
    _exit(0);
}

static std::string read(const fs::path &path)
{
    std::ifstream stream(path);
    return {std::istreambuf_iterator<char>(stream), std::istreambuf_iterator<char>()};
}

// Polls for up to 15 s, enough for the 10 s inter-fan gap.
template <typename Condition>
static bool wait_for(Condition condition)
{
    for (int i = 0; i < 300; ++i) {
        if (condition()) return true;
        usleep(50'000);
    }
    return condition();
}

// Creates the board, in AUTO, and the state directory around it.
static fs::path make_board()
{
    char directory[] = "/tmp/victus-fan-test-XXXXXX";
    if (!mkdtemp(directory)) return {};
    fs::path root(directory);
    board = root / "hwmon0";
    fs::create_directory(board);
    setenv("STATE_DIRECTORY", directory, 1);
    unsetenv("VICTUS_NO_FAN_CONTROL");

    std::ofstream(board / "pwm1_enable") << "2";
    std::ofstream(board / "fan1_target") << "1700";
    std::ofstream(board / "fan2_target") << "1700";
    return root;
}

static bool expect(bool condition, const char *message)
{
    if (!condition) std::cerr << message << '\n';
    return condition;
}
