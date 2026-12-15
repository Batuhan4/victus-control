// GET_KBD_EFFECT_COLOR gives the colour BREATHE pulses, not the dimmed frame
// the keyboard shows at the moment. No keyboard is touched.

#include <array>
#include <cstdio>
#include <cstdlib>
#include <iostream>
#include <mutex>
#include <string>
#include <unistd.h>
#include <vector>

#include "effects.hpp"
#include "keyboard.hpp"

static std::mutex shown_mutex;
static std::array<int, 3> shown = {64, 0, 0};

int keyboard_zone_count() { return 1; }
bool keyboard_rgb_supported() { return true; }
std::string get_keyboard_brightness() { return "255"; }

std::array<int, 3> current_keyboard_rgb()
{
    std::lock_guard<std::mutex> lock(shown_mutex);
    return shown;
}

std::string write_keyboard_colors_raw(const std::vector<std::string> &colors)
{
    std::lock_guard<std::mutex> lock(shown_mutex);
    std::sscanf(colors.at(0).c_str(), "%d %d %d", &shown[0], &shown[1], &shown[2]);
    return "OK";
}

static bool expect(bool condition, const char *message)
{
    if (!condition) std::cerr << message << '\n';
    return condition;
}

int main()
{
    unsetenv("STATE_DIRECTORY");
    bool ok = expect(get_keyboard_effect_color().rfind("ERROR", 0) == 0, "a static keyboard has no effect colour");
    ok &= expect(set_keyboard_effect("BREATHE", "50") == "OK", "BREATHE should start");
    usleep(200'000);
    ok &= expect(current_keyboard_rgb()[0] < 64, "the keyboard should show a dimmed frame");
    ok &= expect(get_keyboard_effect_color() == "64 0 0", "the base colour should be reported undimmed");
    ok &= expect(set_keyboard_effect("BREATHE", "100") == "OK", "the rate should change without restarting BREATHE");
    ok &= expect(get_keyboard_effect() == "BREATHE 100", "the new rate should be reported");
    ok &= expect(get_keyboard_effect_color() == "64 0 0", "a rate change must keep the base colour");
    ok &= expect(set_keyboard_effect("RAINBOW", "50") == "OK", "RAINBOW should start");
    ok &= expect(get_keyboard_effect_color().rfind("ERROR", 0) == 0, "RAINBOW has no colour of its own");
    shutdown_keyboard_effect();
    return ok ? 0 : 1;
}
