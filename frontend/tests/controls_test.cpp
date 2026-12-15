// The real cooling and keyboard cards against a mock backend. The cards are
// never put in a window, but GTK still needs a display to create them: without
// one this is skipped. Built with VICTUS_SOCKET_PATH in a temporary directory,
// so a running backend is out of reach.

#include "mock_backend.hpp"

#include <cmath>
#include <functional>
#include <iostream>
#include <memory>
#include <optional>

#define private public
#include "fan.hpp"
#include "keyboard.hpp"
#undef private

namespace {

bool ok = true;

void expect(bool condition, const std::string &message)
{
    if (!condition) std::cerr << "FAILED: " << message << std::endl;
    ok &= condition;
}

void run_for(int milliseconds)
{
    const gint64 end = g_get_monotonic_time() + milliseconds * 1000;
    while (g_get_monotonic_time() < end) {
        while (g_main_context_iteration(nullptr, FALSE)) {}
        g_usleep(2000);
    }
}

bool wait_for(const std::function<bool()> &condition, int milliseconds = 4000)
{
    for (int waited = 0; waited < milliseconds && !condition(); waited += 10) run_for(10);
    return condition();
}

MockBackend *backend;

bool fans_are(int fan1, int fan2)
{
    return backend->with([&](auto &s) { return s.fans[0] == fan1 && s.fans[1] == fan2; });
}

std::string fans_now()
{
    return backend->with([](auto &s) {
        return s.mode + " " + std::to_string(s.fans[0]) + " " + std::to_string(s.fans[1]);
    });
}

struct Cooling {
    std::shared_ptr<VictusSocketClient> client = std::make_shared<VictusSocketClient>(VICTUS_SOCKET_PATH);
    std::unique_ptr<VictusFanControl> card = std::make_unique<VictusFanControl>(client);
    GtkWidget *page = GTK_WIDGET(g_object_ref_sink(card->get_page()));

    Cooling()
    {
        card->reload();
        expect(wait_for([&] { return !card->current_mode.empty() && card->fans[1].valid; }), "the card should load");
        run_for(100);
    }

    void move_to(int level) { gtk_range_set_value(GTK_RANGE(card->speed_slider), level); }

    // In the order of the application; an answer still held back comes later.
    void close()
    {
        std::thread later([] { g_usleep(300'000); backend->release(); });
        card.reset();
        client.reset();
        later.join();
    }
};

struct Keyboard {
    std::shared_ptr<VictusSocketClient> client = std::make_shared<VictusSocketClient>(VICTUS_SOCKET_PATH);
    std::unique_ptr<VictusKeyboardControl> card = std::make_unique<VictusKeyboardControl>(client);
    GtkWidget *page = GTK_WIDGET(g_object_ref_sink(card->get_page()));

    Keyboard() { read(); }

    void read()
    {
        card->reload();
        run_for(200);
    }

    // The brightest the preview gets during one cycle at the highest speed.
    GdkRGBA peak()
    {
        GdkRGBA top = {0, 0, 0, 1};
        for (int i = 0; i < 130; i++) {
            run_for(10);
            top.red = std::max(top.red, card->shown_colors[0].red);
            top.green = std::max(top.green, card->shown_colors[0].green);
        }
        return top;
    }
};

// ---- fans --------------------------------------------------------------------

void edit_during_reload(const char *held)
{
    Cooling cooling;
    backend->other("SET_FAN_SPEED 1 2000");
    backend->hold(held);
    cooling.card->reload();
    run_for(100);
    cooling.move_to(8);
    run_for(50);
    backend->release();
    expect(wait_for([] { return fans_are(5800, 6100); }, 13000), "the new speed should be sent, not " + fans_now());
}

void edit_before_reload()
{
    Cooling cooling;
    backend->other("SET_FAN_SPEED 1 2000");
    cooling.move_to(8);
    cooling.card->reload();
    run_for(150);
    expect(gtk_range_get_value(GTK_RANGE(cooling.card->speed_slider)) == 8, "a reading must not move the slider back");
    expect(wait_for([] { return fans_are(5800, 6100); }, 13000), "the new speed should be sent, not " + fans_now());
}

void close_before_rest()
{
    Cooling cooling;
    cooling.move_to(8);
    cooling.close();
    expect(wait_for([] { return fans_are(5800, 6100); }), "the last speed should be set, not " + fans_now());
}

void close_before_mode()
{
    backend->with([](auto &s) { s.mode = "AUTO"; s.fans[0] = s.fans[1] = 5800; });
    Cooling cooling;
    backend->hold("SET_FAN_MODE");
    cooling.card->choose_mode("MANUAL");
    run_for(100);
    cooling.close();
    expect(wait_for([] { return fans_are(5800, 6100); }), "Manual should get both speeds, not " + fans_now());
}

void enter_manual_with_second_fan_high()
{
    backend->with([](auto &s) { s.mode = "AUTO"; s.fans[0] = 2000; s.fans[1] = 6100; });
    Cooling cooling;
    cooling.card->choose_mode("MANUAL");
    expect(wait_for([] { return fans_are(5800, 6100); }),
           "entering Manual should account for fan 2's higher speed: " + fans_now());
}

void close_before_fan1()
{
    Cooling cooling;
    backend->hold("SET_FAN_SPEED");
    cooling.move_to(8);
    run_for(400);
    cooling.close();
    expect(wait_for([] { return fans_are(5800, 6100); }), "both fans should be set, not " + fans_now());
}

void close_in_gap()
{
    Cooling cooling;
    cooling.move_to(8);
    run_for(500);
    cooling.close();
    expect(wait_for([] { return fans_are(5800, 6100); }), "both fans should be set, not " + fans_now());
}

void mode_cycle()
{
    Cooling cooling;
    cooling.move_to(8);
    run_for(500);
    backend->other("SET_FAN_MODE AUTO");
    backend->other("SET_FAN_MODE MANUAL");
    run_for(12000);
    expect(fans_are(5800, 2000), "fan 2 must not get a target from before the mode cycle: " + fans_now());
}

void failed_mode()
{
    Cooling cooling;
    cooling.move_to(8);
    run_for(500);
    backend->with([](auto &s) { s.fails["SET_FAN_MODE MAX"] = "ERROR: Failed to write fan mode"; });
    cooling.card->choose_mode("MAX");
    expect(wait_for([] { return fans_are(5800, 6100); }, 13000), "a failed mode must not cancel fan 2: " + fans_now());
    expect(cooling.card->current_mode == "MANUAL", "the card should still show Manual");
}

void failed_speed()
{
    Cooling cooling;
    cooling.move_to(6);
    run_for(500);
    backend->with([](auto &s) { s.fails["fan1"] = "ERROR: Failed to set fan speed"; });
    cooling.move_to(8);
    expect(wait_for([] { return fans_are(4714, 4929); }, 13000), "a failed speed must not cancel fan 2: " + fans_now());
    expect(gtk_widget_has_css_class(cooling.card->manual_note, "error-text"), "the failure should be shown");
}

void failed_fan2()
{
    Cooling cooling;
    backend->with([](auto &s) { s.fails["fan2"] = "ERROR: Failed to set fan speed"; });
    cooling.move_to(8);
    expect(wait_for([&] { return gtk_widget_has_css_class(cooling.card->manual_note, "error-text"); }, 13000),
           "a failure of fan 2 should be shown");
}

void older_backend()
{
    backend->with([](auto &s) { s.old = true; s.mode = "AUTO"; s.fans[0] = s.fans[1] = 5800; });
    Cooling cooling;
    cooling.card->choose_mode("MANUAL");
    expect(wait_for([&] { return cooling.card->pending_mode.empty(); }), "the Manual request should complete");
    expect(fans_now() == "AUTO 5800 5800", "an older backend should remain in AUTO: " + fans_now());
    expect(!backend->seen("SET_FAN_SPEED "), "the client must not split the paired request");
    cooling.card->choose_mode("MAX");
    expect(wait_for([&] { return cooling.card->current_mode == "MAX"; }), "MAX should still work");
}

void older_backend_manual_speed()
{
    backend->with([](auto &s) { s.old = true; });
    Cooling cooling;
    cooling.move_to(8);
    expect(wait_for([&] { return gtk_widget_has_css_class(cooling.card->manual_note, "error-text"); }),
           "the client should report that an update is needed");
    expect(std::string(gtk_label_get_text(GTK_LABEL(cooling.card->manual_note))).find("Update the background service")
               != std::string::npos, "the message should explain how to enable Manual targets");
    expect(!backend->seen("SET_FAN_SPEED "), "the client must not split the paired request");
    expect(fans_now() == "MANUAL 2000 2000", "existing manual targets should stay applied: " + fans_now());
}

void broken_reply(const std::string &bytes)
{
    Cooling cooling;
    backend->with([&](auto &s) { s.raw["SET_FAN_SPEED"] = bytes; });
    cooling.move_to(8);
    run_for(600);
    const auto sent = backend->with([](auto &s) {
        return std::count_if(s.log.begin(), s.log.end(), [](auto &line) { return line.rfind("SET_FAN_SPEED", 0) == 0; });
    });
    expect(sent == 1, "a command whose answer broke off must not be repeated");
    expect(gtk_widget_has_css_class(cooling.card->manual_note, "error-text"), "the failure should be shown");
    cooling.card->reload();
    expect(wait_for([&] { return cooling.client->link() == BackendLink::Connected; }), "the client should reconnect");
}

// ---- keyboard ----------------------------------------------------------------

void speed_then_off()
{
    backend->with([](auto &s) { s.effect = "RAINBOW 50"; });
    Keyboard keyboard;
    gtk_range_set_value(GTK_RANGE(keyboard.card->speed_scale), 90);
    gtk_switch_set_active(GTK_SWITCH(keyboard.card->power_switch), FALSE);
    run_for(800);
    backend->with([](auto &s) {
        expect(s.effect == "RAINBOW 90", "the new speed should be sent, not " + s.effect);
        expect(s.brightness == 0, "the light should stay off");
    });
}

void close_before_speed()
{
    backend->with([](auto &s) { s.effect = "RAINBOW 50"; });
    Keyboard keyboard;
    gtk_range_set_value(GTK_RANGE(keyboard.card->speed_scale), 90);
    keyboard.card.reset();
    keyboard.client.reset();
    backend->with([](auto &s) { expect(s.effect == "RAINBOW 90", "the last speed should be sent, not " + s.effect); });
}

void colour_recovery(const char *type, const char *effect)
{
    backend->with([&](auto &s) {
        s.keyboard = type;
        s.effect = effect;
        s.fails["GET_KEYBOARD_COLOR"] = s.fails["GET_KEYBOARD_ZONE_COLOR"] = "ERROR: RGB File not found";
    });
    Keyboard keyboard;
    if (std::string(effect) != "STATIC 50")
        expect(keyboard.card->rgb_supported, "an animated light has colours, whatever one reading says");
    else
        expect(!keyboard.card->rgb_supported, "a light that never showed a colour is a plain one");
    backend->with([](auto &s) { s.fails.clear(); });
    keyboard.read();
    expect(keyboard.card->rgb_supported, "a later reading should bring the styles back");

    backend->with([](auto &s) {
        s.effect = "STATIC 50";
        s.fails["GET_KEYBOARD_COLOR"] = s.fails["GET_KEYBOARD_ZONE_COLOR"] = "ERROR: RGB File not found";
    });
    keyboard.read();
    expect(keyboard.card->rgb_supported, "one failed reading must not hide the styles again");
}

void rainbow_to_breathe()
{
    Keyboard keyboard;
    keyboard.card->current_effect_speed = 100;
    keyboard.card->choose_style("RAINBOW");
    run_for(200);
    backend->with([](auto &s) { s.colour = "0 255 0"; });   // where the rainbow has got to
    keyboard.card->choose_style("BREATHE");
    run_for(200);
    const GdkRGBA top = keyboard.peak();
    expect(top.green > 0.95 && top.red < 0.05, "the preview should breathe in the colour the keyboard does");
}

void dark_breathe(bool old)
{
    backend->with([&](auto &s) { s.old = old; s.effect = "BREATHE 100"; s.colour = "32 0 0"; s.base = "64 0 0"; });
    Keyboard keyboard;
    const GdkRGBA top = keyboard.peak();
    const std::string note = gtk_label_get_text(GTK_LABEL(keyboard.card->note));
    if (old)
        expect(note.find("roughly") != std::string::npos, "a guessed brightness should be called one");
    else
        expect(std::abs(top.red - 64 / 255.0) < 0.02, "a dark colour should stay dark: " + std::to_string(top.red));
}

void dark_solid_to_breathe()
{
    backend->with([](auto &s) { s.colour = "64 0 0"; });
    Keyboard keyboard;
    keyboard.card->current_effect_speed = 100;
    keyboard.card->choose_style("BREATHE");
    run_for(200);
    const GdkRGBA top = keyboard.peak();
    expect(std::abs(top.red - 64 / 255.0) < 0.02, "a dark colour should stay dark: " + std::to_string(top.red));
}

void phase_while_off()
{
    Keyboard keyboard;
    keyboard.card->current_effect_speed = 90;      // 3.5 s for one cycle
    keyboard.card->choose_style("RAINBOW");
    run_for(300);
    const double before = keyboard.card->preview_phase;
    const gint64 started = g_get_monotonic_time();
    keyboard.card->switch_power(false);
    run_for(1300);
    keyboard.card->switch_power(true);
    run_for(300);
    const double period = 24.0 + 89 / 99.0 * (1.2 - 24.0);
    const double passed = (g_get_monotonic_time() - started) / 1e6 / period;
    double off = keyboard.card->preview_phase - before - passed;
    off -= std::round(off);
    expect(std::abs(off) < 0.05, "the preview should go on while the light is off; it is " + std::to_string(off) + " of a cycle behind");
}

} // namespace

int main(int argc, char **argv)
{
    if (argc != 2) return 1;
    MockBackend mock;
    backend = &mock;
    setenv("HOME", ".", 1);
    if (!gtk_init_check()) {
        mock.clean_up();
        std::cerr << "no display" << std::endl;
        return 77;
    }

    const std::map<std::string, std::function<void()>> scenarios = {
        {"edit-during-support", [] { edit_during_reload("GET_FAN_TARGET_SUPPORT"); }},
        {"edit-during-mode", [] { edit_during_reload("GET_FAN_MODE"); }},
        {"edit-during-target", [] { edit_during_reload("GET_MANUAL_FAN_TARGET"); }},
        {"edit-before-reload", edit_before_reload},
        {"close-before-rest", close_before_rest},
        {"close-before-mode", close_before_mode},
        {"enter-manual-with-second-fan-high", enter_manual_with_second_fan_high},
        {"close-before-fan1", close_before_fan1},
        {"close-in-gap", close_in_gap},
        {"mode-cycle", mode_cycle},
        {"failed-mode", failed_mode},
        {"failed-speed", failed_speed},
        {"failed-fan2", failed_fan2},
        {"older-backend", older_backend},
        {"older-backend-manual-speed", older_backend_manual_speed},
        {"reply-truncated", [] { broken_reply(std::string("\2\0\0\0O", 5)); }},
        {"reply-oversized", [] { broken_reply(std::string("\0\0\1\0", 4)); }},
        {"reply-missing", [] { broken_reply(""); }},
        {"speed-then-off", speed_then_off},
        {"close-before-speed", close_before_speed},
        {"colours-single-animated", [] { colour_recovery("SINGLE_ZONE", "RAINBOW 50"); }},
        {"colours-single-solid", [] { colour_recovery("SINGLE_ZONE", "STATIC 50"); }},
        {"colours-four-animated", [] { colour_recovery("FOUR_ZONE", "FLOW 50"); }},
        {"colours-four-solid", [] { colour_recovery("FOUR_ZONE", "STATIC 50"); }},
        {"rainbow-to-breathe", rainbow_to_breathe},
        {"dark-breathe", [] { dark_breathe(false); }},
        {"dark-breathe-older", [] { dark_breathe(true); }},
        {"dark-solid-to-breathe", dark_solid_to_breathe},
        {"phase-while-off", phase_while_off},
    };
    const auto scenario = scenarios.find(argv[1]);
    if (scenario == scenarios.end()) return 1;
    scenario->second();
    mock.clean_up();
    std::cout.flush();
    // The mock's threads are still waiting for clients.
    _exit(ok ? 0 : 1);
}
