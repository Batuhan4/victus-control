#ifndef FAN_HPP
#define FAN_HPP

#include <gtk/gtk.h>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "charts.hpp"
#include "socket.hpp"

// Four minutes of history at the two-second refresh. Chosen so the four axis
// ticks land on whole minutes (-4m/-3m/-2m/-1m) instead of 3.75/2.5/1.25.
inline constexpr size_t kHistorySamples = 120;

class VictusFanControl
{
public:
    GtkWidget *fan_page;

    // `client` carries what the user asks for. The readings have their own
    // connection, because asking a sleeping GPU for its temperature can take
    // seconds and a click must not wait behind that.
    explicit VictusFanControl(std::shared_ptr<VictusSocketClient> client);
    ~VictusFanControl();

    GtkWidget *get_page() { return fan_page; }

    // Asks the backend again what this board can do and what is active.
    void reload();

    // Called after every round of readings with the state of the connection,
    // and once reload() knows which controls this board has.
    std::function<void(BackendLink)> on_link;
    std::function<void()> on_ready;

private:
    // One reading: caption, dial, number, and a few words on what it means.
    struct Tile {
        GtkWidget *gauge = nullptr;
        GtkWidget *value = nullptr;
        GtkWidget *unit = nullptr;
        GtkWidget *note = nullptr;
        double reading = 0.0;
        bool valid = false;
        double angle = 0.0;    // fans: where the rotor is
    };
    Tile fans[2];
    Tile cpu, gpu;

    // The answer to "is it cool enough, and what are the fans doing".
    enum class Heat { Unknown, Cool, Warm, Hot };
    Heat heat = Heat::Unknown;
    GtkWidget *summary;
    GtkWidget *summary_icon;
    GtkWidget *summary_title;
    GtkWidget *summary_detail;
    GtkWidget *summary_action;      // the way out, offered only when it is hot
    std::string summary_action_mode;

    // Cooling profile: one segmented control, so every profile is visible and
    // one click away, with a line under it saying what the active one does.
    GtkWidget *mode_segments;
    GtkWidget *mode_buttons[4] = {nullptr, nullptr, nullptr, nullptr};
    GtkWidget *mode_description;
    GtkWidget *board_note;

    GtkWidget *manual_box;          // only there while MANUAL is active
    GtkWidget *speed_slider;
    GtkWidget *manual_note;

    std::string support;            // SUPPORTED, UNSUPPORTED or DISABLED
    std::string current_mode;       // what the backend last reported
    std::string pending_mode;       // asked for, not answered yet
    bool syncing = false;           // the code, not the user, moves a control
    std::optional<int> manual_target;
    // Counts the user's changes, so an answer that was already on its way when
    // the user changed something does not put the old state back.
    unsigned changes = 0;
    guint speed_timer = 0;          // waits for the slider to come to rest
    int wanted_level = 1;           // what it will send then
    // The backend sets fan 2 ten seconds after fan 1, with or without this
    // window. True until it has said how that went.
    bool fan2_pending = false;

    // Previous /proc/stat totals, so CPU load is a delta between refreshes
    // rather than the meaningless since-boot average.
    unsigned long long prev_cpu_total = 0;
    unsigned long long prev_cpu_idle = 0;

    // Rolling telemetry: one small chart per unit over a shared time axis.
    struct ChartPanel {
        GtkWidget *box;
        GtkWidget *area;
        GtkWidget *toggles;
        std::vector<ChartSeries> series;
        double min_span, step;
        VictusFanControl *owner;
    };
    GtkWidget *history_box;
    GtkWidget *history_switch;
    SeriesHistory cpu_history{kHistorySamples};
    SeriesHistory gpu_history{kHistorySamples};
    SeriesHistory fan1_history{kHistorySamples};
    SeriesHistory fan2_history{kHistorySamples};
    SeriesHistory cpu_load_history{kHistorySamples};
    SeriesHistory gpu_load_history{kHistorySamples};
    SeriesHistory ram_history{kHistorySamples};
    SeriesHistory vram_history{kHistorySamples};
    ChartPanel panels[3];
    double hover_x = -1.0;          // pointer over the charts, -1 when away
    bool history_enabled = false;

    guint refresh_timer = 0;
    guint rotor_timer = 0;
    gint64 rotor_last_frame_us = 0;
    bool refresh_in_flight = false;
    bool first_round_done = false;
    gint64 refresh_started_us = 0;

    std::shared_ptr<VictusSocketClient> socket_client;
    std::unique_ptr<VictusSocketClient> readings_client;

    void build_summary();
    void build_modes();
    void build_tiles();
    void build_history();

    bool targets_supported() const { return support == "SUPPORTED"; }
    void refresh();
    void show_summary();
    void show_mode();
    void show_mode_error(const std::string &mode, const std::string &reply);
    void show_support();
    void show_manual_note(const std::string &progress = "");
    void choose_mode(const std::string &mode);
    void read_mode(unsigned asked);
    void set_slider(int rpm);
    int slider_level() const;
    void apply_speed(int level);
    void speed_accepted(int level);
    void show_fan2_result(const std::string &result, const std::string &mode);
    void show_speed_error(const std::string &what, const std::string &reply);
    void forget_speed_change();

    void load_history_preference();
    void save_history_preference();

    static GtkWidget *make_tile(Tile &tile, const char *caption, const char *unit,
                                const char *icon, int width,
                                GtkDrawingAreaDrawFunc draw);
    static void show_tile(Tile &tile, const std::string &reply, const char *missing);

    static void on_mode_toggled(GtkToggleButton *button, gpointer data);
    static char *format_speed_level(GtkScale *scale, double value, gpointer data);
    static void on_speed_slider_changed(GtkRange *range, gpointer data);
    static gboolean on_rotor_tick(gpointer data);
    static void on_history_toggled(GObject *sw, GParamSpec *pspec, gpointer data);
    static void on_series_toggled(GtkToggleButton *button, gpointer data);
    static void draw_panel(GtkDrawingArea *area, cairo_t *cr, int w, int h, gpointer data);
    static void draw_fan(GtkDrawingArea *area, cairo_t *cr, int w, int h, gpointer data);
    static void draw_temperature(GtkDrawingArea *area, cairo_t *cr, int w, int h, gpointer data);
};

#endif // FAN_HPP
