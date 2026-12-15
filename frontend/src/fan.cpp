#include "fan.hpp"
#include "gauges.hpp"
#include "socket.hpp"
#include <algorithm>
#include <charconv>
#include <cmath>
#include <cstdlib>
#include <fstream>
#include <iostream>
#include <sstream>
#include <string>
#include <sys/stat.h>
#include <vector>

namespace {

// Total and idle jiffies from /proc/stat. CPU load is the delta between two
// reads; the absolute counters are a since-boot average and say nothing about
// now.
bool read_proc_cpu(unsigned long long *total, unsigned long long *idle)
{
    std::ifstream stat("/proc/stat");
    if (!stat)
        return false;

    std::string cpu_label;
    stat >> cpu_label;
    if (cpu_label != "cpu")
        return false;

    unsigned long long value = 0, sum = 0, idle_sum = 0;
    for (int field = 0; field < 10 && (stat >> value); field++) {
        sum += value;
        if (field == 3 || field == 4)   // idle + iowait
            idle_sum += value;
    }

    *total = sum;
    *idle = idle_sum;
    return sum > 0;
}

double read_ram_percent()
{
    std::ifstream meminfo("/proc/meminfo");
    if (!meminfo)
        return -1.0;

    double total = 0.0, available = 0.0;
    std::string key;
    double value = 0.0;
    std::string unit;
    while (meminfo >> key >> value >> unit) {
        if (key == "MemTotal:") total = value;
        else if (key == "MemAvailable:") available = value;
        if (total > 0.0 && available > 0.0) break;
    }

    if (total <= 0.0)
        return -1.0;
    return ((total - available) / total) * 100.0;
}

// Constants for manual fan control
const int MIN_RPM = 2000;
const int FAN1_MAX_RPM = 5800;
const int FAN2_MAX_RPM = 6100;
const int RPM_STEPS = 8;

// The slider has to rest this long before a speed is sent, so a drag is one
// request and not one per step.
const guint kSliderRestMs = 250;

// A reply that takes longer than this is worth a word.
const gint64 kSlowReplyUs = 6 * G_USEC_PER_SEC;

// The cooling profiles, in the order they are offered. `loud` tints the
// selected segment amber: MAX is a deliberate, noisy choice and should not
// look like the resting state.
struct FanModeInfo {
    const char *id;
    const char *label;
    const char *description;
    bool loud;
};

const FanModeInfo kFanModes[4] = {
    {"AUTO", "Auto",
     "The laptop's firmware runs the fans. Quietest, but slow to react to heat.", false},
    {"BETTER_AUTO", "Better Auto",
     "Speeds the fans up early as the CPU and GPU get warmer or busier. "
     "The best choice for most people.", false},
    {"MANUAL", "Manual",
     "The fans stay at the speed you set, even if the laptop gets hotter.", false},
    {"MAX", "Max",
     "Both fans at full speed all the time. Coolest and loudest.", true},
};

const FanModeInfo *find_mode(const std::string &id)
{
    for (const auto &mode : kFanModes) {
        if (id == mode.id)
            return &mode;
    }
    return nullptr;
}

std::string mode_label(const std::string &id)
{
    const FanModeInfo *mode = find_mode(id);
    return mode ? mode->label : id;
}

int rpm_for_level(int level, int max_rpm)
{
    double step = static_cast<double>(max_rpm - MIN_RPM) / static_cast<double>(RPM_STEPS - 1);
    int rpm = static_cast<int>(std::round(MIN_RPM + (level - 1) * step));
    return std::clamp(rpm, MIN_RPM, max_rpm);
}

// Both fans at a level, the way the backend takes them.
std::string speeds_for(int level)
{
    return std::to_string(rpm_for_level(level, FAN1_MAX_RPM)) + " " +
           std::to_string(rpm_for_level(level, FAN2_MAX_RPM));
}

bool is_error(const std::string &reply) { return reply.rfind("ERROR", 0) == 0; }

// "ERROR: Failed to set fan speed" -> "Failed to set fan speed"
std::string error_detail(const std::string &reply)
{
    size_t start = reply.find_first_not_of(" ", reply.find(':') + 1);
    return start == std::string::npos ? reply : reply.substr(start);
}

void set_text(GtkWidget *label, const std::string &text)
{
    if (text != gtk_label_get_text(GTK_LABEL(label)))
        gtk_label_set_text(GTK_LABEL(label), text.c_str());
    gtk_widget_set_visible(label, !text.empty());
}

void set_class(GtkWidget *widget, const char *name, bool on)
{
    if (on)
        gtk_widget_add_css_class(widget, name);
    else
        gtk_widget_remove_css_class(widget, name);
}

GtkWidget *make_text(const char *css_class, float xalign = 0.0f)
{
    GtkWidget *label = gtk_label_new("");
    gtk_label_set_wrap(GTK_LABEL(label), TRUE);
    gtk_label_set_xalign(GTK_LABEL(label), xalign);
    gtk_widget_add_css_class(label, css_class);
    return label;
}

GtkWidget *make_header(const char *icon_name, const char *title)
{
    GtkWidget *header = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 10);
    GtkWidget *icon = gtk_image_new_from_icon_name(icon_name);
    gtk_widget_add_css_class(icon, "section-icon");
    GtkWidget *label = gtk_label_new(title);
    gtk_widget_add_css_class(label, "section-title");
    gtk_label_set_xalign(GTK_LABEL(label), 0.0f);
    gtk_widget_set_hexpand(label, TRUE);
    gtk_box_append(GTK_BOX(header), icon);
    gtk_box_append(GTK_BOX(header), label);
    return header;
}

bool parse_number(const std::string &text, double *out)
{
    const char *end = text.data() + text.size();
    const auto result = std::from_chars(text.data(), end, *out);
    return result.ec == std::errc{} && result.ptr == end && std::isfinite(*out);
}

} // namespace

VictusFanControl::VictusFanControl(std::shared_ptr<VictusSocketClient> client)
    : socket_client(std::move(client)),
      readings_client(std::make_unique<VictusSocketClient>(VICTUS_SOCKET_PATH))
{
    // No outer margins: this box is the card, and its padding comes from the
    // stylesheet. Margins here would sit outside the card's border.
    fan_page = gtk_box_new(GTK_ORIENTATION_VERTICAL, 16);
    gtk_box_append(GTK_BOX(fan_page), make_header("weather-windy-symbolic", "COOLING"));

    build_summary();
    build_modes();
    build_tiles();
    build_history();

    show_summary();

    rotor_last_frame_us = g_get_monotonic_time();
    rotor_timer = g_timeout_add(33, on_rotor_tick, this);
    refresh_timer = g_timeout_add_seconds(2, [](gpointer data) -> gboolean {
        static_cast<VictusFanControl *>(data)->refresh();
        return G_SOURCE_CONTINUE;
    }, this);
    refresh();
}

VictusFanControl::~VictusFanControl()
{
    g_source_remove(refresh_timer);
    g_source_remove(rotor_timer);
    // Closed before the slider had rested: its last position still counts.
    if (speed_timer != 0)
        socket_client->request(SET_FAN_SPEEDS, speeds_for(wanted_level));
    forget_speed_change();
}

// --- Building the card ------------------------------------------------------

void VictusFanControl::build_summary()
{
    summary = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 14);
    gtk_widget_add_css_class(summary, "summary");

    summary_icon = gtk_image_new_from_icon_name("content-loading-symbolic");
    gtk_widget_set_valign(summary_icon, GTK_ALIGN_CENTER);
    gtk_widget_add_css_class(summary_icon, "summary-badge");

    GtkWidget *text = gtk_box_new(GTK_ORIENTATION_VERTICAL, 2);
    gtk_widget_set_hexpand(text, TRUE);
    gtk_widget_set_valign(text, GTK_ALIGN_CENTER);
    summary_title = make_text("summary-title");
    summary_detail = make_text("summary-detail");
    gtk_box_append(GTK_BOX(text), summary_title);
    gtk_box_append(GTK_BOX(text), summary_detail);

    summary_action = gtk_button_new_with_label("");
    gtk_widget_set_valign(summary_action, GTK_ALIGN_CENTER);
    gtk_widget_add_css_class(summary_action, "primary-action");
    gtk_widget_set_visible(summary_action, FALSE);
    g_signal_connect(summary_action, "clicked", G_CALLBACK(+[](GtkButton *, gpointer data) {
        auto *self = static_cast<VictusFanControl *>(data);
        self->choose_mode(self->summary_action_mode);
    }), this);

    gtk_box_append(GTK_BOX(summary), summary_icon);
    gtk_box_append(GTK_BOX(summary), text);
    gtk_box_append(GTK_BOX(summary), summary_action);
    gtk_box_append(GTK_BOX(fan_page), summary);
}

void VictusFanControl::build_modes()
{
    // A segmented control rather than a dropdown, so the choices are all on
    // show and switching is a single click.
    mode_segments = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 3);
    gtk_box_set_homogeneous(GTK_BOX(mode_segments), TRUE);
    gtk_widget_add_css_class(mode_segments, "segmented");
    gtk_accessible_update_property(GTK_ACCESSIBLE(mode_segments),
                                   GTK_ACCESSIBLE_PROPERTY_LABEL, "Fan mode", -1);
    for (int i = 0; i < 4; i++) {
        mode_buttons[i] = gtk_toggle_button_new_with_label(kFanModes[i].label);
        gtk_widget_set_hexpand(mode_buttons[i], TRUE);
        gtk_widget_set_tooltip_text(mode_buttons[i], kFanModes[i].description);
        if (kFanModes[i].loud)
            gtk_widget_add_css_class(mode_buttons[i], "loud");
        if (i > 0)
            gtk_toggle_button_set_group(GTK_TOGGLE_BUTTON(mode_buttons[i]),
                                        GTK_TOGGLE_BUTTON(mode_buttons[0]));
        g_signal_connect(mode_buttons[i], "toggled", G_CALLBACK(on_mode_toggled), this);
        gtk_box_append(GTK_BOX(mode_segments), mode_buttons[i]);
    }

    GtkWidget *modes = gtk_box_new(GTK_ORIENTATION_VERTICAL, 10);
    gtk_box_append(GTK_BOX(modes), mode_segments);
    mode_description = make_text("status-line");
    gtk_box_append(GTK_BOX(modes), mode_description);
    board_note = make_text("footnote");
    gtk_widget_set_visible(board_note, FALSE);
    gtk_box_append(GTK_BOX(modes), board_note);

    // Manual speed
    manual_box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 4);
    gtk_widget_set_visible(manual_box, FALSE);
    GtkWidget *row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 12);
    GtkWidget *label = gtk_label_new("SPEED");
    gtk_widget_add_css_class(label, "field-label");
    gtk_widget_set_margin_bottom(label, 8);   // level with the rail, not the marks
    gtk_box_append(GTK_BOX(row), label);

    speed_slider = gtk_scale_new_with_range(GTK_ORIENTATION_HORIZONTAL, 1, RPM_STEPS, 1);
    gtk_scale_set_draw_value(GTK_SCALE(speed_slider), TRUE);
    gtk_scale_set_value_pos(GTK_SCALE(speed_slider), GTK_POS_RIGHT);
    gtk_scale_set_format_value_func(GTK_SCALE(speed_slider), format_speed_level, this, nullptr);
    for (int level = 1; level <= RPM_STEPS; level++)
        gtk_scale_add_mark(GTK_SCALE(speed_slider), level, GTK_POS_BOTTOM, nullptr);
    gtk_widget_set_hexpand(speed_slider, TRUE);
    gtk_accessible_update_property(GTK_ACCESSIBLE(speed_slider),
                                   GTK_ACCESSIBLE_PROPERTY_LABEL, "Fan speed", -1);
    g_signal_connect(speed_slider, "value-changed", G_CALLBACK(on_speed_slider_changed), this);
    gtk_box_append(GTK_BOX(row), speed_slider);

    manual_note = make_text("status-line");
    gtk_box_append(GTK_BOX(manual_box), row);
    gtk_box_append(GTK_BOX(manual_box), manual_note);
    gtk_box_append(GTK_BOX(modes), manual_box);

    gtk_box_append(GTK_BOX(fan_page), modes);
}

GtkWidget *VictusFanControl::make_tile(Tile &tile, const char *caption, const char *unit,
                                       const char *icon, int width,
                                       GtkDrawingAreaDrawFunc draw)
{
    GtkWidget *box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 6);
    gtk_widget_set_hexpand(box, TRUE);
    gtk_widget_add_css_class(box, "stat-tile");

    GtkWidget *caption_row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
    GtkWidget *caption_icon = gtk_image_new_from_icon_name(icon);
    gtk_widget_add_css_class(caption_icon, "tile-icon");
    GtkWidget *caption_label = gtk_label_new(caption);
    gtk_widget_add_css_class(caption_label, "field-label");
    gtk_box_append(GTK_BOX(caption_row), caption_icon);
    gtk_box_append(GTK_BOX(caption_row), caption_label);
    gtk_widget_set_halign(caption_row, GTK_ALIGN_CENTER);

    tile.gauge = gtk_drawing_area_new();
    gtk_widget_set_size_request(tile.gauge, width, 92);
    gtk_widget_set_halign(tile.gauge, GTK_ALIGN_CENTER);
    gtk_drawing_area_set_draw_func(GTK_DRAWING_AREA(tile.gauge), draw, &tile, nullptr);

    GtkWidget *value_row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 4);
    gtk_widget_set_halign(value_row, GTK_ALIGN_CENTER);
    tile.value = gtk_label_new("–");
    gtk_widget_add_css_class(tile.value, "readout");
    tile.unit = gtk_label_new(unit);
    gtk_widget_add_css_class(tile.unit, "readout-unit");
    gtk_widget_set_valign(tile.unit, GTK_ALIGN_BASELINE_CENTER);
    gtk_widget_set_valign(tile.value, GTK_ALIGN_BASELINE_CENTER);
    gtk_widget_set_visible(tile.unit, FALSE);
    gtk_box_append(GTK_BOX(value_row), tile.value);
    gtk_box_append(GTK_BOX(value_row), tile.unit);

    tile.note = gtk_label_new("");
    gtk_label_set_ellipsize(GTK_LABEL(tile.note), PANGO_ELLIPSIZE_END);
    gtk_widget_add_css_class(tile.note, "status-line");

    gtk_box_append(GTK_BOX(box), caption_row);
    gtk_box_append(GTK_BOX(box), tile.gauge);
    gtk_box_append(GTK_BOX(box), value_row);
    gtk_box_append(GTK_BOX(box), tile.note);
    return box;
}

void VictusFanControl::build_tiles()
{
    GtkWidget *tiles = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 10);
    gtk_box_set_homogeneous(GTK_BOX(tiles), TRUE);
    gtk_box_append(GTK_BOX(tiles),
        make_tile(cpu, "CPU", "\u00b0C", "computer-symbolic", 46, draw_temperature));
    gtk_box_append(GTK_BOX(tiles),
        make_tile(gpu, "GPU", "\u00b0C", "video-display-symbolic", 46, draw_temperature));
    gtk_box_append(GTK_BOX(tiles),
        make_tile(fans[0], "FAN 1", "RPM", "weather-windy-symbolic", 88, draw_fan));
    gtk_box_append(GTK_BOX(tiles),
        make_tile(fans[1], "FAN 2", "RPM", "weather-windy-symbolic", 88, draw_fan));
    gtk_box_append(GTK_BOX(fan_page), tiles);
}

// --- Talking to the backend -------------------------------------------------

void VictusFanControl::reload()
{
    // What the user changes from here on is newer than any of the answers.
    socket_client->request(GET_FAN_TARGET_SUPPORT, "", [this, asked = changes](const std::string &reply) {
        if (socket_client->link() != BackendLink::Connected)
            return;
        // A backend that does not know the question yet is asked the way it
        // always was; the command itself reports a refusal.
        support = is_error(reply) ? "SUPPORTED" : reply;
        show_support();
        show_mode();        // and an error from before is not news any more
        read_mode(asked);
        if (on_ready)
            on_ready();
    });
}

void VictusFanControl::read_mode(unsigned asked)
{
    socket_client->request(GET_FAN_MODE, "", [this, asked](const std::string &reply) {
        if (asked != changes || is_error(reply))
            return;
        if (reply != current_mode) {
            current_mode = reply;
            show_mode();
            show_summary();
        }

        if (reply != "MANUAL" || !targets_supported())
            return;
        socket_client->request(GET_MANUAL_FAN_TARGET, "", [this, asked](const std::string &target) {
            double rpm = 0.0;
            // A speed that waits to be sent is newer than the active target.
            if (asked != changes || speed_timer != 0 || is_error(target) || !parse_number(target, &rpm))
                return;
            manual_target = static_cast<int>(rpm);
            set_slider(*manual_target);
            if (!fan2_pending && !gtk_widget_has_css_class(manual_note, "error-text"))
                show_manual_note();
        });
    });
}

void VictusFanControl::refresh()
{
    // A slow round is left to finish; the next one starts after it.
    if (refresh_in_flight) {
        if (g_get_monotonic_time() - refresh_started_us > kSlowReplyUs)
            set_text(summary_detail, "Waiting for the background service to answer…");
        return;
    }
    refresh_in_flight = true;
    refresh_started_us = g_get_monotonic_time();

    struct Round {
        std::string fan1, fan2, cpu, gpu, gpu_load, vram, fan2_result;
        unsigned asked;
    };
    auto round = std::make_shared<Round>();
    round->asked = changes;

    auto into = [](std::shared_ptr<Round> keep, std::string Round::*field) {
        return [keep, field](const std::string &reply) { (*keep).*field = reply; };
    };
    readings_client->request(GET_FAN_SPEED, "1", into(round, &Round::fan1));
    readings_client->request(GET_FAN_SPEED, "2", into(round, &Round::fan2));
    readings_client->request(GET_CPU_TEMP, "", into(round, &Round::cpu));
    readings_client->request(GET_GPU_TEMP, "", into(round, &Round::gpu));
    readings_client->request(GET_GPU_USAGE, "", into(round, &Round::gpu_load));
    readings_client->request(GET_GPU_VRAM, "", into(round, &Round::vram));
    if (fan2_pending)
        readings_client->request(GET_FAN_SPEEDS_RESULT, "", into(round, &Round::fan2_result));
    // The mode comes along, because the panel applet or another program may
    // have changed it.
    readings_client->request(GET_FAN_MODE, "", [this, round](const std::string &mode) {
        refresh_in_flight = false;
        const BackendLink link = readings_client->link();
        if (on_link)
            on_link(link);
        if (link != BackendLink::Connected)
            return;

        show_tile(fans[0], round->fan1, "No reading");
        show_tile(fans[1], round->fan2, "No reading");
        show_tile(cpu, round->cpu, "No reading");
        // IDLE: the GPU is powered down, so there is nothing to measure.
        show_tile(gpu, round->gpu, round->gpu == "IDLE" ? "Asleep" : "No reading");

        double cpu_load = -1.0;
        unsigned long long total = 0, idle = 0;
        if (read_proc_cpu(&total, &idle) && prev_cpu_total > 0 && total > prev_cpu_total) {
            double total_delta = static_cast<double>(total - prev_cpu_total);
            double idle_delta = static_cast<double>(idle - prev_cpu_idle);
            cpu_load = std::clamp((1.0 - idle_delta / total_delta) * 100.0, 0.0, 100.0);
        }
        prev_cpu_total = total;
        prev_cpu_idle = idle;

        double ram = read_ram_percent();
        double gpu_load = 0.0;
        bool gpu_load_valid = parse_number(round->gpu_load, &gpu_load);
        double used = 0.0, vram_total = 0.0;
        std::istringstream vram(round->vram);
        bool vram_valid = (vram >> used >> vram_total) && vram_total > 0.0;

        // Recorded even while the charts are hidden, so turning them on shows
        // the period just gone rather than an empty grid.
        const double now = history_clock();
        cpu_history.push(now, cpu.reading, cpu.valid);
        gpu_history.push(now, gpu.reading, gpu.valid);
        fan1_history.push(now, fans[0].reading, fans[0].valid);
        fan2_history.push(now, fans[1].reading, fans[1].valid);
        cpu_load_history.push(now, cpu_load, cpu_load >= 0.0);
        gpu_load_history.push(now, gpu_load, gpu_load_valid);
        ram_history.push(now, ram, ram >= 0.0);
        vram_history.push(now, vram_valid ? used / vram_total * 100.0 : 0.0, vram_valid);
        if (history_enabled) {
            for (auto &panel : panels)
                gtk_widget_queue_draw(panel.area);
        }

        if (!is_error(mode) && round->asked == changes && pending_mode.empty()) {
            if (fan2_pending && !round->fan2_result.empty() && round->fan2_result != "PENDING")
                show_fan2_result(round->fan2_result, mode);
            else if (!current_mode.empty() && mode != current_mode)
                read_mode(changes);
        }
        first_round_done = true;
        show_summary();
    });
}

void VictusFanControl::choose_mode(const std::string &mode)
{
    const unsigned change = ++changes;
    forget_speed_change();
    manual_target.reset();
    pending_mode = mode;
    show_mode();

    std::string arguments = mode;
    int level = 1;
    if (mode == "MANUAL") {
        // Round up to a step that covers both observed speeds. Use the
        // highest step when either fan's speed is unknown.
        int start = RPM_STEPS;
        if (fans[0].valid && fans[1].valid) {
            start = 1;
            while (start < RPM_STEPS &&
                   (rpm_for_level(start, FAN1_MAX_RPM) < fans[0].reading ||
                    rpm_for_level(start, FAN2_MAX_RPM) < fans[1].reading)) {
                ++start;
            }
        }
        set_slider(rpm_for_level(start, FAN1_MAX_RPM));
        level = start;
        arguments += " " + speeds_for(level);
    }

    socket_client->request(SET_FAN_MODE, arguments, [this, change, mode, level](const std::string &reply) {
        // Something newer was chosen while this was on its way.
        if (change != changes)
            return;
        pending_mode.clear();
        if (reply != "OK") {
            std::cerr << "Failed to set fan mode: " << reply << std::endl;
            show_mode();
            // Say which mode is active now; that need not be the one before.
            socket_client->request(GET_FAN_MODE, "", [this, change, mode, reply](const std::string &now) {
                if (change != changes)
                    return;
                if (!is_error(now))
                    current_mode = now;
                show_mode();
                show_mode_error(mode, reply);
                show_summary();
                // Speeds accepted before this are still being set.
                fan2_pending = current_mode == "MANUAL";
                read_mode(change);
            });
            return;
        }

        current_mode = mode;
        if (mode == "MANUAL")
            speed_accepted(level);
        show_mode();
        show_summary();
    });
}

// What was still to be sent or reported about a speed is not news any more.
void VictusFanControl::forget_speed_change()
{
    if (speed_timer != 0)
        g_source_remove(speed_timer);
    speed_timer = 0;
    fan2_pending = false;
}

// Hands both speeds to the backend in one command. It sets fan 1 at once and
// fan 2 after the gap the firmware needs, unless something newer comes first.
void VictusFanControl::apply_speed(int level)
{
    const unsigned change = ++changes;
    forget_speed_change();
    manual_target.reset();

    show_manual_note("Setting the fans…");
    socket_client->request(SET_FAN_SPEEDS, speeds_for(level), [this, change, level](const std::string &reply) {
        if (change != changes)
            return;
        if (reply == "OK") {
            speed_accepted(level);
            return;
        }
        show_speed_error("Could not set the fans", reply);
        read_mode(change);
    });
}

void VictusFanControl::speed_accepted(int level)
{
    manual_target = rpm_for_level(level, FAN1_MAX_RPM);
    fan2_pending = true;
    show_manual_note("Fan 1 is set. Fan 2 follows in 10 seconds.");
}

void VictusFanControl::show_speed_error(const std::string &what, const std::string &reply)
{
    std::cerr << what << ": " << reply << std::endl;
    show_manual_note(what + ": " + error_detail(reply) + ". Move the slider to try again.");
    gtk_widget_add_css_class(manual_note, "error-text");
}

void VictusFanControl::show_fan2_result(const std::string &result, const std::string &mode)
{
    fan2_pending = false;
    // An older backend does not know the question; it answered when all was done.
    const bool failed = is_error(result) && result != "ERROR: Unknown command";
    if (failed && mode != "MANUAL") {
        current_mode = mode;
        show_mode();
        show_mode_error("MANUAL", result);
    } else if (failed) {
        show_speed_error("Could not set fan 2", result);
    } else if (!gtk_widget_has_css_class(manual_note, "error-text")) {
        show_manual_note();
    }
    // Another program may have set other speeds in between.
    read_mode(changes);
}

// --- Showing the state ------------------------------------------------------

void VictusFanControl::show_tile(Tile &tile, const std::string &reply, const char *missing)
{
    tile.valid = !is_error(reply) && parse_number(reply, &tile.reading);
    if (!tile.valid)
        tile.reading = 0.0;

    gtk_label_set_text(GTK_LABEL(tile.value), tile.valid ? reply.c_str() : "–");
    gtk_widget_set_visible(tile.unit, tile.valid);
    gtk_label_set_text(GTK_LABEL(tile.note), tile.valid ? "" : missing);
    gtk_widget_queue_draw(tile.gauge);
}

void VictusFanControl::show_summary()
{
    // Words and thresholds in one place; the colours only repeat them.
    auto judge = [](double celsius) {
        return celsius >= 85.0 ? Heat::Hot : celsius >= 70.0 ? Heat::Warm : Heat::Cool;
    };
    static const char *const kWords[] = {"", "Cool", "Warm", "Hot"};

    for (Tile *tile : {&cpu, &gpu}) {
        Heat level = tile->valid ? judge(tile->reading) : Heat::Unknown;
        set_class(tile->value, "warn", level == Heat::Warm);
        set_class(tile->value, "hot", level == Heat::Hot);
        if (tile->valid)
            gtk_label_set_text(GTK_LABEL(tile->note), kWords[static_cast<int>(level)]);
    }
    for (int i = 0; i < 2; i++) {
        if (!fans[i].valid)
            continue;
        const int max = i == 0 ? FAN1_MAX_RPM : FAN2_MAX_RPM;
        const int percent = std::min(100, static_cast<int>(std::lround(fans[i].reading * 100.0 / max)));
        const std::string note = fans[i].reading <= 0.0 ? "Stopped"
                                                        : std::to_string(percent) + "% of max";
        gtk_label_set_text(GTK_LABEL(fans[i].note), note.c_str());
    }

    const bool any = cpu.valid || gpu.valid;
    const bool cpu_hotter = cpu.valid && (!gpu.valid || cpu.reading >= gpu.reading);
    const double hottest = cpu_hotter ? cpu.reading : gpu.reading;
    // A reading that hovers around a limit does not flip the verdict back and
    // forth: it has to drop three degrees first.
    Heat next = any ? judge(hottest) : Heat::Unknown;
    if (any && next < heat && judge(hottest + 3.0) == heat)
        next = heat;
    heat = next;

    const bool any_fan = fans[0].valid || fans[1].valid;
    const bool loading = !first_round_done;
    std::string title = loading ? "Reading the sensors…" : "Temperature not available";
    if (any)
        title = std::string(kWords[static_cast<int>(heat)]) + ": " +
                std::to_string(static_cast<int>(std::lround(hottest))) + "°C";
    set_text(summary_title, title);

    // What the fans do, then what could be done.
    std::string mode = current_mode;
    std::string detail;
    if (mode == "AUTO")
        detail = "The firmware runs the fans";
    else if (mode == "BETTER_AUTO")
        detail = "Better Auto runs the fans";
    else if (mode == "MANUAL")
        detail = "Fans fixed by you";
    else if (mode == "MAX")
        detail = "Fans set to full speed";
    if (any_fan) {
        const bool stopped = fans[0].reading <= 0.0 && fans[1].reading <= 0.0;
        std::string speeds;
        for (const Tile &fan : fans) {
            if (fan.valid)
                speeds += (speeds.empty() ? "" : " and ") +
                          std::to_string(static_cast<int>(fan.reading));
        }
        if (!detail.empty())
            detail += stopped ? ", they are stopped now" : ", now at " + speeds + " RPM";
    } else if (!loading && !detail.empty()) {
        detail += ", their speed is not reported";
    }
    if (!detail.empty())
        detail += ".";
    if (!loading && !any && !any_fan)
        detail = "The background service runs but cannot read this laptop's sensors. "
                 "The hp-wmi driver may not be loaded.";

    // Said only when it is true: a fixed speed this low while it is this hot.
    if (heat == Heat::Hot && mode == "MANUAL" && fans[0].valid && fans[0].reading < 0.6 * FAN1_MAX_RPM)
        detail += " That is slow for this heat.";

    summary_action_mode.clear();
    if (heat == Heat::Hot) {
        if (mode == "MAX")
            detail += " Closing demanding programs and keeping the vents clear helps.";
        else if (support == "SUPPORTED" && mode != "BETTER_AUTO")
            summary_action_mode = "BETTER_AUTO";
        else if (!support.empty() && support != "DISABLED" && !mode.empty())
            summary_action_mode = "MAX";
    }
    set_text(summary_detail, detail);

    if (!summary_action_mode.empty())
        gtk_button_set_label(GTK_BUTTON(summary_action),
                             ("Switch to " + mode_label(summary_action_mode)).c_str());
    gtk_widget_set_visible(summary_action, !summary_action_mode.empty() && pending_mode.empty());

    gtk_image_set_from_icon_name(GTK_IMAGE(summary_icon),
                                 heat == Heat::Cool      ? "object-select-symbolic"
                                 : heat == Heat::Unknown ? "content-loading-symbolic"
                                                         : "dialog-warning-symbolic");
    if (heat == Heat::Warm)
        gtk_image_set_from_icon_name(GTK_IMAGE(summary_icon), "weather-clear-symbolic");
    set_class(summary, "warn", heat == Heat::Warm);
    set_class(summary, "hot", heat == Heat::Hot);
}

void VictusFanControl::show_mode()
{
    const std::string &shown = pending_mode.empty() ? current_mode : pending_mode;
    const FanModeInfo *active = find_mode(shown);

    syncing = true;
    for (int i = 0; i < 4; i++)
        gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(mode_buttons[i]), active == &kFanModes[i]);
    syncing = false;

    gtk_widget_remove_css_class(mode_description, "error-text");
    std::string text;
    if (!pending_mode.empty())
        text = "Switching to " + mode_label(pending_mode) + "…";
    else if (active != nullptr)
        text = active->description;
    set_text(mode_description, support == "DISABLED" ? "" : text);

    gtk_widget_set_visible(manual_box, targets_supported() && current_mode == "MANUAL" &&
                                           pending_mode.empty());
}

void VictusFanControl::show_mode_error(const std::string &mode, const std::string &reply)
{
    std::string now = find_mode(current_mode)
                            ? " The fans are on " + mode_label(current_mode) + "."
                            : "";
    set_text(mode_description, "Could not switch to " + mode_label(mode) + " (" +
                                   error_detail(reply) + ")." + now);
    gtk_widget_add_css_class(mode_description, "error-text");
}

// Boards whose firmware refuses software fan control never expose fan*_target,
// so neither manual speed nor Better Auto (which steers the fans through the
// same targets) can work there: both are removed rather than shown greyed out.
// With VICTUS_NO_FAN_CONTROL=1 the backend leaves the fans to the firmware
// altogether, so there is no mode to choose and the card is telemetry only.
void VictusFanControl::show_support()
{
    const bool disabled = support == "DISABLED";
    gtk_widget_set_visible(mode_segments, !disabled);
    gtk_widget_set_visible(mode_buttons[1], targets_supported());  // Better Auto
    gtk_widget_set_visible(mode_buttons[2], targets_supported());  // Manual

    set_text(board_note,
             disabled ? "Fan control is switched off on this laptop (VICTUS_NO_FAN_CONTROL=1), "
                        "so the firmware runs the fans and there is nothing to choose here."
             : targets_supported() ? ""
                                   : "Better Auto and Manual are missing because this laptop's "
                                     "firmware does not accept fan speeds.");
}

void VictusFanControl::show_manual_note(const std::string &progress)
{
    gtk_widget_remove_css_class(manual_note, "error-text");
    if (!progress.empty()) {
        set_text(manual_note, progress);
        return;
    }
    const int level = slider_level();
    const int fan1 = manual_target ? *manual_target : rpm_for_level(level, FAN1_MAX_RPM);
    set_text(manual_note, "Fan 1 at " + std::to_string(fan1) + " RPM, fan 2 at about " +
                              std::to_string(rpm_for_level(level, FAN2_MAX_RPM)) + " RPM.");
}

// --- Controls ---------------------------------------------------------------

void VictusFanControl::on_mode_toggled(GtkToggleButton *button, gpointer data)
{
    VictusFanControl *self = static_cast<VictusFanControl *>(data);

    // "toggled" also fires for the segment being switched off, and for the
    // programmatic sync from the backend's state; neither is a user choice.
    if (self->syncing || !gtk_toggle_button_get_active(button))
        return;

    for (int i = 0; i < 4; i++) {
        if (self->mode_buttons[i] == GTK_WIDGET(button))
            self->choose_mode(kFanModes[i].id);
    }
}

int VictusFanControl::slider_level() const
{
    return std::clamp(static_cast<int>(std::lround(gtk_range_get_value(GTK_RANGE(speed_slider)))),
                      1, RPM_STEPS);
}

void VictusFanControl::set_slider(int rpm)
{
    const double step = static_cast<double>(FAN1_MAX_RPM - MIN_RPM) / (RPM_STEPS - 1);
    const int level = static_cast<int>(std::round((rpm - MIN_RPM) / step)) + 1;
    syncing = true;
    gtk_range_set_value(GTK_RANGE(speed_slider), std::clamp(level, 1, RPM_STEPS));
    syncing = false;
    gtk_scale_set_format_value_func(GTK_SCALE(speed_slider), format_speed_level, this, nullptr);
}

void VictusFanControl::on_speed_slider_changed(GtkRange *range, gpointer data)
{
    VictusFanControl *self = static_cast<VictusFanControl *>(data);
    if (self->syncing || self->current_mode != "MANUAL")
        return;

    // Counts from now, or a reading of the old target would move the slider
    // back under the pointer.
    self->changes++;
    self->forget_speed_change();
    self->manual_target.reset();
    gtk_scale_set_format_value_func(GTK_SCALE(range), format_speed_level, self, nullptr);
    self->show_manual_note("Setting the fans…");
    self->wanted_level = self->slider_level();
    self->speed_timer = g_timeout_add(kSliderRestMs, [](gpointer data) -> gboolean {
        auto *self = static_cast<VictusFanControl *>(data);
        self->speed_timer = 0;
        self->apply_speed(self->wanted_level);
        return G_SOURCE_REMOVE;
    }, self);
}

// Shows the speed the level stands for, since "5" alone means nothing.
char *VictusFanControl::format_speed_level(GtkScale *scale, double value, gpointer data)
{
    auto *self = static_cast<VictusFanControl *>(data);
    if (self->manual_target && value == gtk_range_get_value(GTK_RANGE(scale)))
        return g_strdup_printf("%d RPM", *self->manual_target);

    int level = std::clamp(static_cast<int>(std::lround(value)), 1, RPM_STEPS);
    return g_strdup_printf("%d RPM", rpm_for_level(level, FAN1_MAX_RPM));
}

// --- Dials ------------------------------------------------------------------

gboolean VictusFanControl::on_rotor_tick(gpointer data)
{
    VictusFanControl *self = static_cast<VictusFanControl *>(data);

    gint64 now_us = g_get_monotonic_time();
    double elapsed = (now_us - self->rotor_last_frame_us) / 1000000.0;
    self->rotor_last_frame_us = now_us;

    gboolean animate = TRUE;
    g_object_get(gtk_widget_get_settings(self->fan_page), "gtk-enable-animations", &animate, nullptr);
    if (!animate || !gtk_widget_get_mapped(self->fan_page))
        return G_SOURCE_CONTINUE;

    // Real fans turn far too fast to render honestly (3000 RPM is 50 rev/s), so
    // the drawn rotation is scaled down while staying proportional to the
    // measured speed. Slow enough to follow a blade and not to pull the eye
    // away from the rest of the window.
    const double kVisualRevPerRpmSecond = 1.0 / 7200.0;
    for (Tile &fan : self->fans) {
        if (fan.reading <= 0.0)
            continue;
        fan.angle = std::fmod(fan.angle + elapsed * fan.reading * kVisualRevPerRpmSecond * 2.0 * M_PI,
                              2.0 * M_PI);
        gtk_widget_queue_draw(fan.gauge);
    }
    return G_SOURCE_CONTINUE;
}

void VictusFanControl::draw_fan(GtkDrawingArea *, cairo_t *cr, int w, int h, gpointer data)
{
    // Either fan may be drawn against the larger limit: the two differ by 5%,
    // less than the ring can show.
    const Tile *fan = static_cast<const Tile *>(data);
    draw_fan_rotor(cr, w, h, fan->angle, fan->reading / FAN2_MAX_RPM, fan->reading > 0.0);
}

void VictusFanControl::draw_temperature(GtkDrawingArea *, cairo_t *cr, int w, int h, gpointer data)
{
    const Tile *tile = static_cast<const Tile *>(data);
    draw_thermometer(cr, w, h, tile->reading, 100.0, tile->valid);
}

// --- Telemetry history ------------------------------------------------------

namespace {

// Deliberately not the amber/red/green used for temperature status, which are
// reserved for state and must not double as series identity. One colour per
// part, the same in every chart: the CPU is blue in temperature and in load.
// Validated per chart on the card surface for colour blindness (worst adjacent
// dE 8.4), normal vision (19.7) and 3:1 contrast.
constexpr double kCpuColour[3]  = {0x39 / 255.0, 0x87 / 255.0, 0xe5 / 255.0};   // blue
constexpr double kGpuColour[3]  = {0xd9 / 255.0, 0x59 / 255.0, 0x26 / 255.0};   // orange
constexpr double kRamColour[3]  = {0x19 / 255.0, 0x9e / 255.0, 0x70 / 255.0};   // aqua
constexpr double kVramColour[3] = {0xc9 / 255.0, 0x85 / 255.0, 0x00 / 255.0};   // yellow
constexpr double kFan1Colour[3] = {0xd5 / 255.0, 0x51 / 255.0, 0x81 / 255.0};   // magenta
constexpr double kFan2Colour[3] = {0x90 / 255.0, 0x85 / 255.0, 0xe9 / 255.0};   // violet

std::string history_config_path()
{
    const char *home = std::getenv("HOME");
    if (home == nullptr)
        return "";
    return std::string(home) + "/.config/victus-control/history.conf";
}

} // namespace

void VictusFanControl::build_history()
{
    GtkWidget *header = make_header("document-open-recent-symbolic", "HISTORY");
    history_switch = gtk_switch_new();
    gtk_widget_set_valign(history_switch, GTK_ALIGN_CENTER);
    gtk_widget_add_css_class(history_switch, "power-switch");
    gtk_widget_set_tooltip_text(history_switch, "Show the last four minutes");
    gtk_accessible_update_property(GTK_ACCESSIBLE(history_switch),
                                   GTK_ACCESSIBLE_PROPERTY_LABEL, "Show history", -1);
    gtk_box_append(GTK_BOX(header), history_switch);
    gtk_box_append(GTK_BOX(fan_page), header);

    history_box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 14);

    struct SeriesSpec {
        const SeriesHistory *history;
        const char *label;
        const double *colour;
        bool visible;
    };
    struct PanelSpec {
        const char *title;
        const char *unit;
        double min_span, step;
        std::vector<SeriesSpec> series;
    };
    // Load and memory start hidden and are a click away.
    const PanelSpec specs[3] = {
        {"Temperature, °C", "°", 15.0, 5.0,
         {{&cpu_history, "CPU", kCpuColour, true}, {&gpu_history, "GPU", kGpuColour, true}}},
        {"Fan speed, RPM", "", 400.0, 200.0,
         {{&fan1_history, "Fan 1", kFan1Colour, true}, {&fan2_history, "Fan 2", kFan2Colour, true}}},
        {"Load and memory, %", "%", 25.0, 10.0,
         {{&cpu_load_history, "CPU", kCpuColour, false}, {&gpu_load_history, "GPU", kGpuColour, false},
          {&ram_history, "RAM", kRamColour, false}, {&vram_history, "VRAM", kVramColour, false}}},
    };

    for (int p = 0; p < 3; p++) {
        ChartPanel &panel = panels[p];
        panel.owner = this;
        panel.min_span = specs[p].min_span;
        panel.step = specs[p].step;
        panel.box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 4);

        GtkWidget *title = gtk_label_new(specs[p].title);
        gtk_label_set_xalign(GTK_LABEL(title), 0.0f);
        gtk_label_set_ellipsize(GTK_LABEL(title), PANGO_ELLIPSIZE_END);
        gtk_widget_set_hexpand(title, TRUE);
        gtk_widget_add_css_class(title, "status-line");

        panel.toggles = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
        gtk_box_append(GTK_BOX(panel.toggles), title);

        panel.area = gtk_drawing_area_new();
        gtk_widget_set_size_request(panel.area, 240, 118);
        gtk_widget_set_hexpand(panel.area, TRUE);
        gtk_drawing_area_set_draw_func(GTK_DRAWING_AREA(panel.area), draw_panel, &panel, nullptr);

        // Pointing at one chart reads all of them at the same moment.
        GtkEventController *motion = gtk_event_controller_motion_new();
        auto hover = +[](GtkEventControllerMotion *, double x, double, gpointer data) {
            auto *self = static_cast<VictusFanControl *>(data);
            self->hover_x = x;
            for (auto &each : self->panels)
                gtk_widget_queue_draw(each.area);
        };
        g_signal_connect(motion, "motion", G_CALLBACK(hover), this);
        g_signal_connect(motion, "leave", G_CALLBACK(+[](GtkEventControllerMotion *, gpointer data) {
            auto *self = static_cast<VictusFanControl *>(data);
            self->hover_x = -1.0;
            for (auto &each : self->panels)
                gtk_widget_queue_draw(each.area);
        }), this);
        gtk_widget_add_controller(panel.area, motion);

        panel.series.reserve(specs[p].series.size());
        bool any = false;
        for (const SeriesSpec &spec : specs[p].series) {
            ChartSeries series;
            series.history = spec.history;
            series.label = spec.label;
            series.r = spec.colour[0];
            series.g = spec.colour[1];
            series.b = spec.colour[2];
            series.visible = spec.visible;
            series.unit = specs[p].unit;
            panel.series.push_back(series);
            any = any || spec.visible;

            // The legend is also the switch for each line.
            GtkWidget *toggle = gtk_toggle_button_new();
            GtkWidget *content = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
            GtkWidget *key = gtk_drawing_area_new();
            gtk_widget_set_size_request(key, 12, 12);
            gtk_widget_set_valign(key, GTK_ALIGN_CENTER);
            gtk_drawing_area_set_draw_func(GTK_DRAWING_AREA(key),
                [](GtkDrawingArea *area, cairo_t *cr, int w, int h, gpointer data) {
                    const double *colour = static_cast<const double *>(data);
                    GtkWidget *button = gtk_widget_get_ancestor(GTK_WIDGET(area), GTK_TYPE_TOGGLE_BUTTON);
                    draw_legend_key(cr, w, h, colour,
                                    gtk_toggle_button_get_active(GTK_TOGGLE_BUTTON(button)));
                }, const_cast<double *>(spec.colour), nullptr);
            gtk_box_append(GTK_BOX(content), key);
            gtk_box_append(GTK_BOX(content), gtk_label_new(spec.label));
            gtk_button_set_child(GTK_BUTTON(toggle), content);
            gtk_widget_add_css_class(toggle, "legend");
            gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(toggle), spec.visible);
            gtk_widget_set_tooltip_text(toggle, "Show or hide this line");
            g_object_set_data(G_OBJECT(toggle), "series", GINT_TO_POINTER(panel.series.size() - 1));
            g_signal_connect(toggle, "toggled", G_CALLBACK(on_series_toggled), &panel);
            gtk_box_append(GTK_BOX(panel.toggles), toggle);
        }
        gtk_widget_set_visible(panel.area, any);

        gtk_box_append(GTK_BOX(panel.box), panel.toggles);
        gtk_box_append(GTK_BOX(panel.box), panel.area);
        gtk_box_append(GTK_BOX(history_box), panel.box);
    }
    gtk_box_append(GTK_BOX(fan_page), history_box);

    load_history_preference();
    gtk_switch_set_active(GTK_SWITCH(history_switch), history_enabled);
    gtk_widget_set_visible(history_box, history_enabled);
    g_signal_connect(history_switch, "notify::active", G_CALLBACK(on_history_toggled), this);
}

void VictusFanControl::load_history_preference()
{
    std::string path = history_config_path();
    if (path.empty())
        return;

    std::ifstream file(path);
    if (!file)
        return;

    std::string value;
    std::getline(file, value);
    history_enabled = (value == "1");
}

void VictusFanControl::save_history_preference()
{
    std::string path = history_config_path();
    if (path.empty())
        return;

    // The directory already holds presets.conf, but the app may never have
    // written one on a fresh profile.
    std::string dir = path.substr(0, path.find_last_of('/'));
    mkdir(dir.c_str(), 0755);

    std::ofstream file(path, std::ios::trunc);
    if (file)
        file << (history_enabled ? "1" : "0") << "\n";
}

void VictusFanControl::on_history_toggled(GObject *sw, GParamSpec *, gpointer data)
{
    VictusFanControl *self = static_cast<VictusFanControl *>(data);

    self->history_enabled = gtk_switch_get_active(GTK_SWITCH(sw));
    gtk_widget_set_visible(self->history_box, self->history_enabled);
    self->save_history_preference();
}

void VictusFanControl::on_series_toggled(GtkToggleButton *button, gpointer data)
{
    ChartPanel *panel = static_cast<ChartPanel *>(data);
    const int index = GPOINTER_TO_INT(g_object_get_data(G_OBJECT(button), "series"));
    panel->series[index].visible = gtk_toggle_button_get_active(button);

    // Without a line there is nothing to plot; the buttons stay to bring one back.
    bool any = false;
    for (const auto &series : panel->series)
        any = any || series.visible;
    gtk_widget_set_visible(panel->area, any);
    gtk_widget_queue_draw(panel->area);
    gtk_widget_queue_draw(GTK_WIDGET(button));
}

void VictusFanControl::draw_panel(GtkDrawingArea *, cairo_t *cr, int w, int h, gpointer data)
{
    const ChartPanel *panel = static_cast<const ChartPanel *>(data);
    double low = 0.0, high = 1.0;
    auto_y_range(panel->series, panel->min_span, panel->step, 0.0, &low, &high);
    draw_history_chart(cr, w, h, panel->series, low, high, kHistorySeconds,
                       history_clock(), panel->owner->hover_x);
}
