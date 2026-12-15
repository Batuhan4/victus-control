#ifndef KEYBOARD_HPP
#define KEYBOARD_HPP

#include <gtk/gtk.h>
#include <memory>
#include <string>
#include <vector>
#include "socket.hpp"

class VictusKeyboardControl
{
public:
  GtkWidget *keyboard_page;

  explicit VictusKeyboardControl(std::shared_ptr<VictusSocketClient> client);
  ~VictusKeyboardControl();

  GtkWidget *get_page() { return keyboard_page; }

  // Reads what the keyboard can do and what it shows now. The card stays hidden
  // until the answer is in, and for good on boards the backend reports as NONE,
  // which have no backlight to control.
  void reload();

private:
  static constexpr int kZones = 4;

  std::shared_ptr<VictusSocketClient> socket_client;

  std::string keyboard_type;  // "SINGLE_ZONE", "FOUR_ZONE" or "NONE"
  bool rgb_supported = true;  // false: the light can only be switched on and off
  bool colours_seen = false;  // the light has shown a colour at least once
  bool was_silent = false;    // the last reading got nothing but errors
  bool keyboard_enabled = false;
  GdkRGBA zone_colors[kZones];  // the colours chosen; a single zone uses the first
  GdkRGBA shown_colors[kZones]; // what the preview draws, which an effect changes

  std::string current_effect = "STATIC";   // STATIC / RAINBOW / BREATHE / FLOW
  int current_effect_speed = 50;

  // Counts the user's changes, so an answer that was already on its way when
  // the user changed something does not put the old state back.
  unsigned changes = 0;
  bool syncing = false;         // the code, not the user, moves a control

  GtkWidget *power_label;
  GtkWidget *power_switch;
  GtkWidget *keyboard_visual;
  GtkWidget *note;              // what limits the controls below, or what failed
  GtkWidget *style_row;
  GtkWidget *style_buttons[4];
  GtkWidget *speed_row;
  GtkWidget *speed_scale;
  guint speed_timer = 0;        // waits for the slider to come to rest

  GtkWidget *colour_rows;       // only shown while the SOLID style is selected
  GtkWidget *zone_row;
  GtkWidget *zone_buttons[kZones + 1];
  int selected_zone = -1;       // -1: the whole keyboard
  int hovered_zone = -1;
  struct Swatch {
    GtkWidget *button;
    GtkWidget *area;
    GdkRGBA colour;
    bool selected;
  };
  std::vector<std::unique_ptr<Swatch>> swatches;
  GtkWidget *colour_label;

  // What BREATHE pulses. `breathe_exact` is false while that is a guess from
  // the dimmed frame on the keyboard.
  GdkRGBA breathe_base = {1.0f, 1.0f, 1.0f, 1.0f};
  bool breathe_exact = false;
  bool phase_sampled = false;   // the preview runs in step with the keyboard

  // Drives the on-screen preview so the drawn keyboard animates along with the
  // real one. Runs locally rather than polling the backend every frame.
  guint preview_tick_id = 0;
  double preview_phase = 0.0;
  gint64 preview_last_frame_us = 0;
  bool preview_running = false; // counts on while the light is off, as the backend does

  bool four_zones() const { return keyboard_type == "FOUR_ZONE"; }

  void build_header();
  void build_preview();
  void build_style_controls();
  void build_colour_controls();

  void show_state();
  void show_colour();
  void show_error(const std::string &what, const std::string &reply);
  void read_colours();
  void read_breathe_base();

  void choose_style(const std::string &effect);
  void choose_colour(const GdkRGBA &colour);
  void choose_zone(int zone);
  void switch_power(bool on);
  void send(ServerCommands type, const std::string &arguments, const std::string &failure);

  void update_preview();
  void advance_phase();
  int zone_at(double x, double y) const;

  static void draw_keyboard_visual(GtkDrawingArea *area, cairo_t *cr, int width,
                                   int height, gpointer data);
  static void draw_swatch(GtkDrawingArea *area, cairo_t *cr, int width,
                          int height, gpointer data);
  static void on_choose_color_clicked(GtkWidget *widget, gpointer data);
  static void on_speed_changed(GtkRange *range, gpointer data);
  static gboolean on_preview_tick(gpointer data);
};

#endif
