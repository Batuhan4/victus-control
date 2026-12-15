#include "keyboard.hpp"
#include <algorithm>
#include <cmath>
#include <gtk/gtk.h>
#include <iostream>
#include <sstream>

namespace {

constexpr int kKeyboardRows = 4;
constexpr int kKeyboardColumns = 16;
constexpr int kKeySize = 24;
constexpr int kKeySpacing = 4;
constexpr int kDeckPadding = 12;
constexpr int kDeckWidth =
    kKeyboardColumns * (kKeySize + kKeySpacing) - kKeySpacing + 2 * kDeckPadding;
constexpr int kDeckHeight =
    kKeyboardRows * (kKeySize + kKeySpacing) - kKeySpacing + 2 * kDeckPadding;

// The slider has to rest this long before a speed is sent, so a drag is one
// request and not one per step.
constexpr guint kSliderRestMs = 250;

struct Style {
  const char *command;
  const char *label;
  const char *description;
};

constexpr Style kStyles[4] = {
    {"STATIC", "Solid", ""},
    {"RAINBOW", "Rainbow", "The whole keyboard goes through all colours."},
    {"BREATHE", "Breathe",
     "Your last colour fades in and out. To breathe in another one, pick it "
     "under Solid first."},
    {"FLOW", "Flow", "The colours travel across the keyboard from left to right."},
};

// The same names and values as in the GNOME extension.
struct Preset {
  const char *name;
  int red, green, blue;
};

constexpr Preset kPresets[] = {
    {"White", 255, 255, 255}, {"Red", 255, 0, 0},     {"Orange", 255, 128, 0},
    {"Yellow", 255, 255, 0},  {"Green", 0, 255, 0},   {"Cyan", 0, 255, 255},
    {"Blue", 0, 0, 255},      {"Purple", 128, 0, 255}, {"Magenta", 255, 0, 255},
};

// The zones as the user sees them, left to right, with the backend's numbers.
struct Zone {
  int index;
  const char *label;
};

constexpr Zone kZoneChoices[] = {
    {-1, "All"}, {2, "Left"}, {3, "WASD"}, {1, "Middle"}, {0, "Right"}};

// Cycle period at the slowest and fastest speed. Kept in step with the same
// constants in backend/src/effects.cpp so the preview runs at the rate the
// keyboard actually animates.
constexpr double kSlowestPeriodSec = 24.0;
constexpr double kFastestPeriodSec = 1.2;

// Zones left to right: far left, WASD, middle, right — the path the colour
// travels along in FLOW.
constexpr int kFlowOrder[4] = {2, 3, 1, 0};

double effect_period(int speed) {
  double t = (std::clamp(speed, 1, 100) - 1.0) / 99.0;
  return kSlowestPeriodSec + t * (kFastestPeriodSec - kSlowestPeriodSec);
}

bool parse_rgb_triplet(const std::string &rgb_string, GdkRGBA *color) {
  std::stringstream ss(rgb_string);
  int red;
  int green;
  int blue;
  char extra;

  if (!(ss >> red >> green >> blue))
    return false;

  if (ss >> extra)
    return false;

  if (red < 0 || red > 255 || green < 0 || green > 255 || blue < 0 ||
      blue > 255)
    return false;

  *color = {static_cast<float>(red / 255.0), static_cast<float>(green / 255.0), static_cast<float>(blue / 255.0), 1.0f};
  return true;
}

int channel(float value) { return static_cast<int>(std::lround(value * 255.0)); }

std::string rgb_triplet(const GdkRGBA &color) {
  return std::to_string(channel(color.red)) + " " +
         std::to_string(channel(color.green)) + " " +
         std::to_string(channel(color.blue));
}

bool same_colour(const GdkRGBA &a, const GdkRGBA &b) {
  return rgb_triplet(a) == rgb_triplet(b);
}

// "Red" for the colours that have a name here, "#12AB34" for the others.
std::string colour_name(const GdkRGBA &color) {
  for (const Preset &preset : kPresets) {
    if (channel(color.red) == preset.red && channel(color.green) == preset.green &&
        channel(color.blue) == preset.blue)
      return preset.name;
  }
  char hex[8];
  g_snprintf(hex, sizeof(hex), "#%02X%02X%02X", channel(color.red),
             channel(color.green), channel(color.blue));
  return hex;
}

bool is_error(const std::string &reply) { return reply.rfind("ERROR", 0) == 0; }

GdkRGBA hsv_to_rgba(double hue, double saturation, double value) {
  hue -= std::floor(hue);

  double sector = hue * 6.0;
  int index = static_cast<int>(sector) % 6;
  double fraction = sector - std::floor(sector);

  double p = value * (1.0 - saturation);
  double q = value * (1.0 - saturation * fraction);
  double t = value * (1.0 - saturation * (1.0 - fraction));

  GdkRGBA rgba = {0.0f, 0.0f, 0.0f, 1.0f};
  switch (index) {
  case 0: rgba.red = value; rgba.green = t;     rgba.blue = p;     break;
  case 1: rgba.red = q;     rgba.green = value; rgba.blue = p;     break;
  case 2: rgba.red = p;     rgba.green = value; rgba.blue = t;     break;
  case 3: rgba.red = p;     rgba.green = q;     rgba.blue = value; break;
  case 4: rgba.red = t;     rgba.green = p;     rgba.blue = value; break;
  default: rgba.red = value; rgba.green = p;    rgba.blue = q;     break;
  }
  return rgba;
}

// Inverse of hsv_to_rgba for fully saturated colours: recovers the position in
// the hue cycle, so the preview can be started in step with the keyboard.
double rgba_to_hue(const GdkRGBA &color) {
  double r = color.red, g = color.green, b = color.blue;
  double max = std::max({r, g, b});
  double min = std::min({r, g, b});
  double delta = max - min;

  if (delta <= 0.0)
    return 0.0;

  double hue;
  if (max == r)
    hue = (g - b) / delta;
  else if (max == g)
    hue = 2.0 + (b - r) / delta;
  else
    hue = 4.0 + (r - g) / delta;

  hue /= 6.0;
  return hue - std::floor(hue);
}

int get_zone_at_position(int row, int col) {
  // Zone 03 (WASD):  W=row0,col2  A=row1,col1  S=row1,col2  D=row1,col3
  if ((row == 1 && col == 2) || // W
      (row == 2 && col == 1) || // A
      (row == 2 && col == 2) || // S
      (row == 2 && col == 3)) { // D
    return 3;
  }
  // Zone 02 (Left side, excluding WASD): cols 0-4 except WASD
  else if (col <= 4) {
    return 2;
  }
  // Zone 01 (Middle): cols 5-11
  else if (col <= 11) {
    return 1;
  }
  // Zone 00 (Right side): cols 12+
  else {
    return 0;
  }
}

void rounded_rect(cairo_t *cr, double x, double y, double w, double h,
                  double radius) {
  cairo_new_sub_path(cr);
  cairo_arc(cr, x + w - radius, y + radius,     radius, -G_PI / 2, 0);
  cairo_arc(cr, x + w - radius, y + h - radius, radius, 0, G_PI / 2);
  cairo_arc(cr, x + radius,     y + h - radius, radius, G_PI / 2, G_PI);
  cairo_arc(cr, x + radius,     y + radius,     radius, G_PI, 1.5 * G_PI);
  cairo_close_path(cr);
}

// Draws one key: an unlit dark cap, the backlight colour over it, and a few
// expanding translucent passes standing in for a glow (cairo has no blur).
// Glow strength follows the colour's brightness, so a dim colour does not
// bloom like a bright one.
void draw_key(cairo_t *cr, double x, double y, double w, double h,
              const GdkRGBA &color, bool lit) {
  const double radius = 4.0;
  double brightness = 0.299 * color.red + 0.587 * color.green + 0.114 * color.blue;

  if (lit && brightness > 0.02) {
    for (int pass = 3; pass >= 1; pass--) {
      double spread = pass * 2.5;
      double alpha = 0.055 * brightness * (4 - pass);
      cairo_set_source_rgba(cr, color.red, color.green, color.blue, alpha);
      rounded_rect(cr, x - spread, y - spread, w + spread * 2, h + spread * 2,
                   radius + spread);
      cairo_fill(cr);
    }
  }

  // Unlit key cap, so the keyboard still reads as a keyboard when it is off.
  cairo_set_source_rgb(cr, 0.10, 0.13, 0.18);
  rounded_rect(cr, x, y, w, h, radius);
  cairo_fill(cr);

  if (lit) {
    cairo_set_source_rgba(cr, color.red, color.green, color.blue, 0.92);
    rounded_rect(cr, x + 1, y + 1, w - 2, h - 2, radius - 1);
    cairo_fill(cr);
  }

  // Top bevel: a thin brighter edge that suggests a moulded key cap.
  cairo_set_source_rgba(cr, 1.0, 1.0, 1.0, lit ? 0.22 : 0.06);
  cairo_set_line_width(cr, 1.0);
  cairo_move_to(cr, x + radius, y + 1.0);
  cairo_line_to(cr, x + w - radius, y + 1.0);
  cairo_stroke(cr);
}

GtkWidget *make_row(const char *caption) {
  GtkWidget *row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 12);
  GtkWidget *label = gtk_label_new(caption);
  gtk_widget_add_css_class(label, "field-label");
  gtk_widget_add_css_class(label, "row-label");
  gtk_label_set_xalign(GTK_LABEL(label), 0.0f);
  gtk_box_append(GTK_BOX(row), label);
  return row;
}

// A segmented control: grouped toggle buttons, which are drawn entirely by
// this app's stylesheet. Radio indicators are painted by the desktop theme
// and came out as mismatched boxes on some of them.
GtkWidget *make_segments(const char *name) {
  GtkWidget *segments = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 3);
  gtk_box_set_homogeneous(GTK_BOX(segments), TRUE);
  gtk_widget_set_hexpand(segments, TRUE);
  gtk_widget_add_css_class(segments, "segmented");
  gtk_accessible_update_property(GTK_ACCESSIBLE(segments),
                                 GTK_ACCESSIBLE_PROPERTY_LABEL, name, -1);
  return segments;
}

GtkWidget *add_segment(GtkWidget *segments, const char *label, GtkWidget *group) {
  GtkWidget *button = gtk_toggle_button_new_with_label(label);
  gtk_widget_set_hexpand(button, TRUE);
  if (group != nullptr)
    gtk_toggle_button_set_group(GTK_TOGGLE_BUTTON(button), GTK_TOGGLE_BUTTON(group));
  gtk_box_append(GTK_BOX(segments), button);
  return button;
}

} // namespace

VictusKeyboardControl::VictusKeyboardControl(
    std::shared_ptr<VictusSocketClient> client)
    : socket_client(std::move(client)) {
  for (int i = 0; i < kZones; i++)
    zone_colors[i] = shown_colors[i] = {1.0, 1.0, 1.0, 1.0};

  // No outer margins: this box is the card, padded by the stylesheet.
  keyboard_page = gtk_box_new(GTK_ORIENTATION_VERTICAL, 14);
  gtk_widget_set_visible(keyboard_page, FALSE);

  build_header();
  build_preview();
  build_style_controls();
  build_colour_controls();
}

VictusKeyboardControl::~VictusKeyboardControl() {
  if (preview_tick_id != 0)
    g_source_remove(preview_tick_id);
  // Closed before the slider had rested: its last position still counts.
  if (speed_timer != 0) {
    g_source_remove(speed_timer);
    socket_client->request(SET_KBD_EFFECT, current_effect + " " + std::to_string(current_effect_speed));
  }
}

// --- Building the card ------------------------------------------------------

void VictusKeyboardControl::build_header() {
  GtkWidget *header = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 10);
  GtkWidget *header_icon =
      gtk_image_new_from_icon_name("input-keyboard-symbolic");
  gtk_widget_add_css_class(header_icon, "section-icon");
  GtkWidget *header_label = gtk_label_new("KEYBOARD LIGHTING");
  gtk_label_set_xalign(GTK_LABEL(header_label), 0.0f);
  gtk_widget_set_hexpand(header_label, TRUE);
  gtk_widget_add_css_class(header_label, "section-title");

  power_label = gtk_label_new("");
  gtk_widget_add_css_class(power_label, "status-line");
  power_switch = gtk_switch_new();
  gtk_widget_set_valign(power_switch, GTK_ALIGN_CENTER);
  gtk_widget_add_css_class(power_switch, "power-switch");
  gtk_accessible_update_property(GTK_ACCESSIBLE(power_switch),
                                 GTK_ACCESSIBLE_PROPERTY_LABEL,
                                 "Keyboard light", -1);
  g_signal_connect(power_switch, "notify::active",
                   G_CALLBACK(+[](GObject *sw, GParamSpec *, gpointer data) {
                     auto *self = static_cast<VictusKeyboardControl *>(data);
                     if (!self->syncing)
                       self->switch_power(gtk_switch_get_active(GTK_SWITCH(sw)));
                   }),
                   this);

  gtk_box_append(GTK_BOX(header), header_icon);
  gtk_box_append(GTK_BOX(header), header_label);
  gtk_box_append(GTK_BOX(header), power_label);
  gtk_box_append(GTK_BOX(header), power_switch);
  gtk_box_append(GTK_BOX(keyboard_page), header);
}

void VictusKeyboardControl::build_preview() {
  // The preview is the centrepiece of the card, so it goes directly under the
  // header. It shrinks with the window instead of setting its smallest width.
  keyboard_visual = gtk_drawing_area_new();
  gtk_widget_set_size_request(keyboard_visual, 280, 136);
  gtk_drawing_area_set_draw_func(GTK_DRAWING_AREA(keyboard_visual),
                                 draw_keyboard_visual, this, nullptr);

  // On four-zone boards a click selects the zone to recolour; the buttons
  // below do the same from the keyboard.
  GtkEventController *motion = gtk_event_controller_motion_new();
  g_signal_connect(motion, "motion",
                   G_CALLBACK(+[](GtkEventControllerMotion *, double x, double y, gpointer data) {
                     auto *self = static_cast<VictusKeyboardControl *>(data);
                     int zone = self->zone_at(x, y);
                     if (zone == self->hovered_zone)
                       return;
                     self->hovered_zone = zone;
                     gtk_widget_set_cursor_from_name(self->keyboard_visual,
                                                     zone >= 0 ? "pointer" : nullptr);
                     gtk_widget_queue_draw(self->keyboard_visual);
                   }),
                   this);
  g_signal_connect(motion, "leave",
                   G_CALLBACK(+[](GtkEventControllerMotion *, gpointer data) {
                     auto *self = static_cast<VictusKeyboardControl *>(data);
                     self->hovered_zone = -1;
                     gtk_widget_queue_draw(self->keyboard_visual);
                   }),
                   this);
  gtk_widget_add_controller(keyboard_visual, motion);

  GtkGesture *click = gtk_gesture_click_new();
  g_signal_connect(click, "pressed",
                   G_CALLBACK(+[](GtkGestureClick *, int, double x, double y, gpointer data) {
                     auto *self = static_cast<VictusKeyboardControl *>(data);
                     int zone = self->zone_at(x, y);
                     if (zone >= 0)
                       self->choose_zone(zone);
                   }),
                   this);
  gtk_widget_add_controller(keyboard_visual, GTK_EVENT_CONTROLLER(click));
  gtk_box_append(GTK_BOX(keyboard_page), keyboard_visual);
}

void VictusKeyboardControl::build_style_controls() {
  style_row = make_row("STYLE");
  GtkWidget *segments = make_segments("Lighting style");
  for (int i = 0; i < 4; i++) {
    style_buttons[i] = add_segment(segments, kStyles[i].label,
                                   i > 0 ? style_buttons[0] : nullptr);
    g_object_set_data(G_OBJECT(style_buttons[i]), "style", GINT_TO_POINTER(i));
    g_signal_connect(style_buttons[i], "toggled",
                     G_CALLBACK(+[](GtkToggleButton *button, gpointer data) {
                       // Also fires for the button being switched off.
                       auto *self = static_cast<VictusKeyboardControl *>(data);
                       if (self->syncing || !gtk_toggle_button_get_active(button))
                         return;
                       int style = GPOINTER_TO_INT(g_object_get_data(G_OBJECT(button), "style"));
                       self->choose_style(kStyles[style].command);
                     }),
                     this);
  }
  gtk_box_append(GTK_BOX(style_row), segments);
  gtk_box_append(GTK_BOX(keyboard_page), style_row);

  speed_row = make_row("SPEED");
  speed_scale = gtk_scale_new_with_range(GTK_ORIENTATION_HORIZONTAL, 1, 100, 1);
  gtk_scale_set_draw_value(GTK_SCALE(speed_scale), TRUE);
  gtk_scale_set_value_pos(GTK_SCALE(speed_scale), GTK_POS_RIGHT);
  // The time one cycle takes means more than a number from 1 to 100.
  gtk_scale_set_format_value_func(
      GTK_SCALE(speed_scale),
      [](GtkScale *, double value, gpointer) {
        return g_strdup_printf("every %.0f s", effect_period(static_cast<int>(value)));
      },
      nullptr, nullptr);
  gtk_widget_set_hexpand(speed_scale, TRUE);
  gtk_accessible_update_property(GTK_ACCESSIBLE(speed_scale),
                                 GTK_ACCESSIBLE_PROPERTY_LABEL, "Effect speed", -1);
  g_signal_connect(speed_scale, "value-changed", G_CALLBACK(on_speed_changed), this);
  gtk_box_append(GTK_BOX(speed_row), speed_scale);
  gtk_box_append(GTK_BOX(keyboard_page), speed_row);
}

void VictusKeyboardControl::build_colour_controls() {
  colour_rows = gtk_box_new(GTK_ORIENTATION_VERTICAL, 14);

  zone_row = make_row("KEYS");
  GtkWidget *zones = make_segments("Keys to colour");
  for (int i = 0; i <= kZones; i++) {
    zone_buttons[i] = add_segment(zones, kZoneChoices[i].label,
                                  i > 0 ? zone_buttons[0] : nullptr);
    g_object_set_data(G_OBJECT(zone_buttons[i]), "zone",
                      GINT_TO_POINTER(kZoneChoices[i].index));
    g_signal_connect(zone_buttons[i], "toggled",
                     G_CALLBACK(+[](GtkToggleButton *button, gpointer data) {
                       auto *self = static_cast<VictusKeyboardControl *>(data);
                       if (!self->syncing && gtk_toggle_button_get_active(button))
                         self->choose_zone(GPOINTER_TO_INT(
                             g_object_get_data(G_OBJECT(button), "zone")));
                     }),
                     this);
  }
  gtk_box_append(GTK_BOX(zone_row), zones);
  gtk_box_append(GTK_BOX(colour_rows), zone_row);

  GtkWidget *colour_row = make_row("COLOUR");
  GtkWidget *flow = gtk_flow_box_new();
  gtk_flow_box_set_selection_mode(GTK_FLOW_BOX(flow), GTK_SELECTION_NONE);
  gtk_flow_box_set_min_children_per_line(GTK_FLOW_BOX(flow), 5);
  gtk_flow_box_set_max_children_per_line(GTK_FLOW_BOX(flow), 10);
  gtk_flow_box_set_column_spacing(GTK_FLOW_BOX(flow), 4);
  gtk_flow_box_set_row_spacing(GTK_FLOW_BOX(flow), 4);
  gtk_widget_set_hexpand(flow, TRUE);

  auto add_to_flow = [flow](GtkWidget *widget) {
    GtkWidget *child = gtk_flow_box_child_new();
    gtk_flow_box_child_set_child(GTK_FLOW_BOX_CHILD(child), widget);
    gtk_widget_set_focusable(child, FALSE);
    gtk_widget_set_halign(child, GTK_ALIGN_START);
    gtk_flow_box_append(GTK_FLOW_BOX(flow), child);
  };
  for (const Preset &preset : kPresets) {
    auto swatch = std::make_unique<Swatch>();
    swatch->colour = {preset.red / 255.0f, preset.green / 255.0f,
                      preset.blue / 255.0f, 1.0f};
    swatch->selected = false;
    swatch->area = gtk_drawing_area_new();
    gtk_widget_set_size_request(swatch->area, 26, 26);
    gtk_drawing_area_set_draw_func(GTK_DRAWING_AREA(swatch->area), draw_swatch,
                                   swatch.get(), nullptr);
    swatch->button = gtk_button_new();
    gtk_button_set_child(GTK_BUTTON(swatch->button), swatch->area);
    gtk_widget_add_css_class(swatch->button, "swatch");
    gtk_widget_set_tooltip_text(swatch->button, preset.name);
    gtk_accessible_update_property(GTK_ACCESSIBLE(swatch->button),
                                   GTK_ACCESSIBLE_PROPERTY_LABEL, preset.name, -1);
    g_object_set_data(G_OBJECT(swatch->button), "colour", &swatch->colour);
    g_signal_connect(swatch->button, "clicked",
                     G_CALLBACK(+[](GtkButton *button, gpointer data) {
                       static_cast<VictusKeyboardControl *>(data)->choose_colour(
                           *static_cast<GdkRGBA *>(
                               g_object_get_data(G_OBJECT(button), "colour")));
                     }),
                     this);
    add_to_flow(swatch->button);
    swatches.push_back(std::move(swatch));
  }
  GtkWidget *more = gtk_button_new_with_label("Other…");
  gtk_widget_set_tooltip_text(more, "Choose any colour");
  gtk_widget_set_valign(more, GTK_ALIGN_CENTER);
  g_signal_connect(more, "clicked", G_CALLBACK(on_choose_color_clicked), this);
  gtk_box_append(GTK_BOX(colour_row), flow);
  gtk_box_append(GTK_BOX(colour_row), more);
  gtk_box_append(GTK_BOX(colour_rows), colour_row);

  colour_label = gtk_label_new("");
  gtk_label_set_wrap(GTK_LABEL(colour_label), TRUE);
  gtk_label_set_xalign(GTK_LABEL(colour_label), 0.0f);
  gtk_widget_add_css_class(colour_label, "status-line");
  gtk_box_append(GTK_BOX(colour_rows), colour_label);
  gtk_box_append(GTK_BOX(keyboard_page), colour_rows);

  note = gtk_label_new("");
  gtk_label_set_wrap(GTK_LABEL(note), TRUE);
  gtk_label_set_xalign(GTK_LABEL(note), 0.0f);
  gtk_widget_add_css_class(note, "status-line");
  gtk_box_append(GTK_BOX(keyboard_page), note);
}

// --- Talking to the backend -------------------------------------------------

void VictusKeyboardControl::reload() {
  struct Answers {
    std::string type, brightness;
  };
  auto answers = std::make_shared<Answers>();
  const unsigned asked = changes;

  socket_client->request(GET_KEYBOARD_TYPE, "", [answers](const std::string &reply) {
    answers->type = reply;
  });
  socket_client->request(GET_KBD_BRIGHTNESS, "", [answers](const std::string &reply) {
    answers->brightness = reply;
  });
  socket_client->request(GET_KBD_EFFECT, "", [this, answers, asked](const std::string &effect) {
    if (asked != changes || socket_client->link() != BackendLink::Connected)
      return;

    // A failed answer says nothing about the keyboard: keep what is known.
    if (!is_error(answers->type))
      keyboard_type = answers->type;
    else if (keyboard_type.empty())
      keyboard_type = "SINGLE_ZONE";
    gtk_widget_set_visible(keyboard_page, keyboard_type != "NONE");
    if (keyboard_type == "NONE")
      return;

    if (!is_error(answers->brightness))
      keyboard_enabled = answers->brightness != "0";

    std::istringstream stream(effect);
    std::string name;
    int speed = 0;
    stream >> name >> speed;
    const std::string before = current_effect;
    advance_phase();
    for (const Style &style : kStyles) {
      if (name == style.command)
        current_effect = name;
    }
    if (before != current_effect)
      breathe_exact = phase_sampled = false;
    // A speed that waits to be sent is newer than the active one.
    if (speed >= 1 && speed <= 100 && speed_timer == 0)
      current_effect_speed = speed;
    // Only a light with colours can be animated.
    if (current_effect != "STATIC")
      rgb_supported = true;

    const bool silent = is_error(answers->brightness) && is_error(effect);
    if (was_silent && !silent)
      gtk_widget_remove_css_class(note, "error-text");
    was_silent = silent;
    show_state();
    if (silent)
      show_error("The keyboard light does not answer", answers->brightness);
    read_colours();
  });
}

// What the keyboard shows. During an animation that is the frame of the moment:
// good for starting the preview in step, but not the colour the user chose.
void VictusKeyboardControl::read_colours() {
  const unsigned asked = changes;
  const bool animated = current_effect != "STATIC";
  if (current_effect == "BREATHE") {
    read_breathe_base();
    return;
  }
  if (animated && phase_sampled)
    return;

  const int zones = four_zones() && !animated ? kZones : 1;
  for (int zone = 0; zone < zones; zone++) {
    const bool by_zone = zones > 1;
    socket_client->request(
        by_zone ? GET_KEYBOARD_ZONE_COLOR : GET_KEYBOARD_COLOR,
        by_zone ? std::to_string(zone) : "",
        [this, asked, animated, by_zone, zone, zones](const std::string &reply) {
          if (asked != changes)
            return;

          GdkRGBA color;
          if (!parse_rgb_triplet(reply, &color)) {
            // A light that never showed a colour is taken for a plain
            // backlight, until a later reading says otherwise. One that did
            // has only failed to answer.
            rgb_supported = colours_seen || animated;
            show_state();
            return;
          }
          rgb_supported = colours_seen = true;

          if (!animated) {
            zone_colors[zone] = color;
            if (!by_zone)
              std::fill(zone_colors, zone_colors + kZones, color);
          } else {
            preview_phase = rgba_to_hue(color);
            preview_last_frame_us = g_get_monotonic_time();
            // While the light is off the keyboard keeps its last frame.
            phase_sampled = keyboard_enabled;
            // GET_KEYBOARD_COLOR reports zone 0, which FLOW paints ahead of the
            // base phase by its position along the keyboard.
            if (current_effect == "FLOW") {
              for (int position = 0; position < kZones; position++) {
                if (kFlowOrder[position] == 0)
                  preview_phase -= static_cast<double>(position) / kZones;
              }
              preview_phase -= std::floor(preview_phase);
            }
          }
          if (zone == zones - 1)
            show_state();
        });
  }
}

void VictusKeyboardControl::read_breathe_base() {
  socket_client->request(GET_KBD_EFFECT_COLOR, "", [this, asked = changes](const std::string &reply) {
    if (asked != changes)
      return;
    if (parse_rgb_triplet(reply, &breathe_base)) {
      breathe_exact = true;
      show_state();
      return;
    }
    if (breathe_exact)
      return;
    // An older backend only tells the frame of the moment, somewhere between
    // dim and full. The same hue at full strength is the closest guess.
    socket_client->request(GET_KEYBOARD_COLOR, "", [this, asked](const std::string &reply) {
      GdkRGBA color;
      if (asked != changes || !parse_rgb_triplet(reply, &color))
        return;
      const float top = std::max({color.red, color.green, color.blue});
      if (top > 0.0f)
        breathe_base = {color.red / top, color.green / top, color.blue / top, 1.0f};
      show_state();
    });
  });
}

// Sends one change and reads back what came of it. The controls already show
// the new state; a refusal is said and then undone by the reading.
void VictusKeyboardControl::send(ServerCommands type, const std::string &arguments,
                                 const std::string &failure) {
  const unsigned change = ++changes;
  socket_client->request(type, arguments, [this, change, failure](const std::string &reply) {
    if (change != changes)
      return;
    if (reply != "OK") {
      std::cerr << failure << ": " << reply << std::endl;
      show_error(failure, reply);
    }
    reload();
  });
}

void VictusKeyboardControl::switch_power(bool on) {
  keyboard_enabled = on;
  gtk_widget_remove_css_class(note, "error-text");
  show_state();
  send(SET_KBD_BRIGHTNESS, on ? "255" : "0",
       on ? "Could not switch the light on" : "Could not switch the light off");
}

void VictusKeyboardControl::choose_style(const std::string &effect) {
  if (speed_timer != 0) {
    g_source_remove(speed_timer);
    speed_timer = 0;
  }
  advance_phase();
  if (effect != current_effect && effect == "BREATHE") {
    // It takes up the colour the keyboard shows at that moment, or white.
    breathe_exact = current_effect == "STATIC";
    breathe_base = breathe_exact ? zone_colors[0] : shown_colors[0];
    if (same_colour(breathe_base, {0.0f, 0.0f, 0.0f, 1.0f}))
      breathe_base = {1.0f, 1.0f, 1.0f, 1.0f};
  }
  if (current_effect == "STATIC" && effect != "STATIC") {
    preview_phase = 0.0;
    phase_sampled = true;
  }
  current_effect = effect;
  gtk_widget_remove_css_class(note, "error-text");
  show_state();
  send(SET_KBD_EFFECT, effect + " " + std::to_string(current_effect_speed),
       "Could not change the style");
}

void VictusKeyboardControl::choose_colour(const GdkRGBA &colour) {
  gtk_widget_remove_css_class(note, "error-text");
  if (four_zones() && selected_zone >= 0) {
    zone_colors[selected_zone] = colour;
    show_state();
    send(SET_KEYBOARD_ZONE_COLOR,
         std::to_string(selected_zone) + " " + rgb_triplet(colour),
         "Could not change the colour");
    return;
  }
  std::fill(zone_colors, zone_colors + kZones, colour);
  show_state();
  send(SET_KEYBOARD_COLOR, rgb_triplet(colour), "Could not change the colour");
}

void VictusKeyboardControl::choose_zone(int zone) {
  selected_zone = zone;
  show_state();
}

void VictusKeyboardControl::on_speed_changed(GtkRange *range, gpointer data) {
  VictusKeyboardControl *self = static_cast<VictusKeyboardControl *>(data);
  if (self->syncing)
    return;

  // The preview follows at once, the keyboard when the slider rests.
  self->advance_phase();
  self->current_effect_speed = static_cast<int>(gtk_range_get_value(range));
  self->changes++;
  if (self->speed_timer != 0)
    g_source_remove(self->speed_timer);
  self->speed_timer = g_timeout_add(kSliderRestMs, [](gpointer data) -> gboolean {
    auto *self = static_cast<VictusKeyboardControl *>(data);
    self->speed_timer = 0;
    self->choose_style(self->current_effect);
    return G_SOURCE_REMOVE;
  }, self);
}

void VictusKeyboardControl::on_choose_color_clicked(GtkWidget *widget,
                                                    gpointer data) {
  VictusKeyboardControl *self = static_cast<VictusKeyboardControl *>(data);
  GtkWindow *toplevel = GTK_WINDOW(gtk_widget_get_root(widget));

  GtkColorDialog *dialog = gtk_color_dialog_new();
  gtk_color_dialog_set_title(dialog, "Keyboard colour");
  gtk_color_dialog_set_modal(dialog, TRUE);
  gtk_color_dialog_set_with_alpha(dialog, FALSE);

  gtk_color_dialog_choose_rgba(
      dialog, toplevel, &self->zone_colors[std::max(0, self->selected_zone)],
      nullptr,
      [](GObject *source, GAsyncResult *result, gpointer user_data) {
        GError *error = nullptr;
        GdkRGBA *color = gtk_color_dialog_choose_rgba_finish(
            GTK_COLOR_DIALOG(source), result, &error);
        if (color) {
          static_cast<VictusKeyboardControl *>(user_data)->choose_colour(*color);
          gdk_rgba_free(color);
        } else if (error && error->code != GTK_DIALOG_ERROR_DISMISSED) {
          std::cerr << "Color dialog error: " << error->message << std::endl;
        }
        g_clear_error(&error);
      },
      self);
  g_object_unref(dialog);
}

// --- Showing the state ------------------------------------------------------

// Puts every control in step with the state. Nothing here talks back to the
// backend, and controls that would do nothing are not there at all.
void VictusKeyboardControl::show_state() {
  const bool solid = current_effect == "STATIC";

  syncing = true;
  gtk_switch_set_active(GTK_SWITCH(power_switch), keyboard_enabled);
  for (int i = 0; i < 4; i++)
    gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(style_buttons[i]),
                                 current_effect == kStyles[i].command);
  gtk_range_set_value(GTK_RANGE(speed_scale), current_effect_speed);
  for (int i = 0; i <= kZones; i++)
    gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(zone_buttons[i]),
                                 selected_zone == kZoneChoices[i].index);
  syncing = false;

  gtk_label_set_text(GTK_LABEL(power_label), keyboard_enabled ? "On" : "Off");
  gtk_widget_set_visible(style_row, rgb_supported);
  // FLOW needs zones for the colour to travel across.
  gtk_widget_set_visible(style_buttons[3], four_zones());
  gtk_widget_set_visible(speed_row, rgb_supported && !solid);
  gtk_widget_set_visible(colour_rows, rgb_supported && solid);
  gtk_widget_set_visible(zone_row, four_zones());

  if (!gtk_widget_has_css_class(note, "error-text")) {
    std::string text;
    if (!rgb_supported)
      text = "This keyboard's light has no colours, so it can only be switched on and off.";
    else if (!keyboard_enabled)
      text = solid && four_zones() ? "The light is off. Choosing a colour switches it on."
                                   : "The light is off. Changes show when you switch it on.";
    else
      for (const Style &style : kStyles)
        if (current_effect == style.command)
          text = style.description;
    if (keyboard_enabled && current_effect == "BREATHE" && !breathe_exact)
      text += " The preview only shows roughly how bright it gets.";
    gtk_label_set_text(GTK_LABEL(note), text.c_str());
    gtk_widget_set_visible(note, !text.empty());
  }

  show_colour();
  update_preview();
}

void VictusKeyboardControl::show_colour() {
  bool uniform = true;
  for (const GdkRGBA &color : zone_colors)
    uniform = uniform && same_colour(color, zone_colors[0]);

  const bool one = !four_zones() || selected_zone >= 0 || uniform;
  const GdkRGBA &chosen = zone_colors[std::max(0, selected_zone)];
  for (auto &swatch : swatches) {
    const bool selected = one && same_colour(swatch->colour, chosen);
    if (swatch->selected != selected) {
      swatch->selected = selected;
      gtk_widget_queue_draw(swatch->area);
    }
  }

  std::string text;
  if (!four_zones() || uniform) {
    text = colour_name(zone_colors[0]);
  } else {
    for (const Zone &zone : kZoneChoices) {
      if (zone.index >= 0)
        text += (text.empty() ? "" : "   ") + std::string(zone.label) + ": " +
                colour_name(zone_colors[zone.index]);
    }
  }
  gtk_label_set_text(GTK_LABEL(colour_label), ("Now: " + text).c_str());
}

void VictusKeyboardControl::show_error(const std::string &what,
                                       const std::string &reply) {
  size_t start = reply.find_first_not_of(" ", reply.find(':') + 1);
  std::string detail = start == std::string::npos ? reply : reply.substr(start);
  gtk_label_set_text(GTK_LABEL(note), (what + " (" + detail + ").").c_str());
  gtk_widget_add_css_class(note, "error-text");
  gtk_widget_set_visible(note, TRUE);
}

// --- The drawn keyboard -----------------------------------------------------

namespace {

// Where the deck sits in the widget: centred, and smaller in a narrow window.
double deck_transform(double width, double height, double *x, double *y) {
  double scale = std::min({1.0, width / kDeckWidth, height / kDeckHeight});
  *x = (width - kDeckWidth * scale) / 2.0;
  *y = (height - kDeckHeight * scale) / 2.0;
  return scale;
}

} // namespace

// The zone under the pointer, -1 outside the keys and wherever zones do not
// exist or cannot be coloured now.
int VictusKeyboardControl::zone_at(double x, double y) const {
  if (!four_zones() || current_effect != "STATIC")
    return -1;

  double origin_x, origin_y;
  double scale = deck_transform(gtk_widget_get_width(keyboard_visual),
                                gtk_widget_get_height(keyboard_visual),
                                &origin_x, &origin_y);
  int col = static_cast<int>(std::floor(((x - origin_x) / scale - kDeckPadding) / (kKeySize + kKeySpacing)));
  int row = static_cast<int>(std::floor(((y - origin_y) / scale - kDeckPadding) / (kKeySize + kKeySpacing)));
  if (row < 0 || row >= kKeyboardRows || col < 0 || col >= kKeyboardColumns)
    return -1;
  return get_zone_at_position(row, col);
}

void VictusKeyboardControl::draw_keyboard_visual(GtkDrawingArea *, cairo_t *cr,
                                                 int width, int height,
                                                 gpointer data) {
  VictusKeyboardControl *self = static_cast<VictusKeyboardControl *>(data);

  double origin_x, origin_y;
  double scale = deck_transform(width, height, &origin_x, &origin_y);
  cairo_translate(cr, origin_x, origin_y);
  cairo_scale(cr, scale, scale);

  // Chassis the keys sit in, so the panel reads as a laptop deck rather than
  // squares floating on the window background.
  cairo_set_source_rgb(cr, 0.043, 0.055, 0.075);
  rounded_rect(cr, 0.5, 0.5, kDeckWidth - 1, kDeckHeight - 1, 8.0);
  cairo_fill_preserve(cr);
  cairo_set_source_rgb(cr, 0.14, 0.19, 0.25);
  cairo_set_line_width(cr, 1.0);
  cairo_stroke(cr);

  const bool choosing = self->four_zones() && self->current_effect == "STATIC";
  for (int row = 0; row < kKeyboardRows; row++) {
    for (int col = 0; col < kKeyboardColumns; col++) {
      const double x = kDeckPadding + col * (kKeySize + kKeySpacing);
      const double y = kDeckPadding + row * (kKeySize + kKeySpacing);
      const int zone = self->four_zones() ? get_zone_at_position(row, col) : 0;

      draw_key(cr, x, y, kKeySize, kKeySize, self->shown_colors[zone],
               self->keyboard_enabled);

      // Outline the zone a colour would go to, and more faintly the one under
      // the pointer.
      if (choosing && (zone == self->selected_zone || zone == self->hovered_zone)) {
        cairo_set_source_rgba(cr, 1.0, 1.0, 1.0, zone == self->selected_zone ? 1.0 : 0.55);
        cairo_set_line_width(cr, 2.0);
        rounded_rect(cr, x - 1.5, y - 1.5, kKeySize + 3, kKeySize + 3, 5.0);
        cairo_stroke(cr);
      }
    }
  }
}

void VictusKeyboardControl::draw_swatch(GtkDrawingArea *, cairo_t *cr, int width,
                                        int height, gpointer data) {
  const Swatch *swatch = static_cast<const Swatch *>(data);
  const GdkRGBA &c = swatch->colour;
  const double cx = width / 2.0, cy = height / 2.0;

  cairo_set_source_rgb(cr, c.red, c.green, c.blue);
  cairo_arc(cr, cx, cy, std::min(width, height) / 2.0 - 1.0, 0, 2 * G_PI);
  cairo_fill_preserve(cr);
  cairo_set_source_rgba(cr, 1.0, 1.0, 1.0, 0.35);
  cairo_set_line_width(cr, 1.0);
  cairo_stroke(cr);

  if (swatch->selected) {
    // A tick, so the choice does not depend on telling colours apart.
    const double luminance = 0.299 * c.red + 0.587 * c.green + 0.114 * c.blue;
    const double ink = luminance > 0.45 ? 0.0 : 1.0;
    cairo_set_source_rgb(cr, ink, ink, ink);
    cairo_set_line_width(cr, 2.5);
    cairo_move_to(cr, cx - 5.5, cy + 0.5);
    cairo_line_to(cr, cx - 1.5, cy + 4.5);
    cairo_line_to(cr, cx + 5.5, cy - 4.0);
    cairo_stroke(cr);
  }
}

// The backend owns the animation and drives the real keyboard. This runs a
// matching one on the drawn keyboard, so the preview shows what the hardware is
// doing without polling the backend every frame.
void VictusKeyboardControl::update_preview() {
  const bool running = rgb_supported && current_effect != "STATIC";
  if (running && !preview_running)
    preview_last_frame_us = g_get_monotonic_time();
  preview_running = running;

  const bool animate = running && keyboard_enabled;
  if (animate && preview_tick_id == 0) {
    preview_tick_id = g_timeout_add(33, on_preview_tick, this);
  } else if (!animate && preview_tick_id != 0) {
    g_source_remove(preview_tick_id);
    preview_tick_id = 0;
  }
  if (!animate) {
    for (int zone = 0; zone < kZones; zone++)
      shown_colors[zone] = rgb_supported ? zone_colors[zone] : GdkRGBA{1.0f, 1.0f, 1.0f, 1.0f};
  }
  gtk_widget_queue_draw(keyboard_visual);
}

// Up to now at the current speed, so this comes before a change of speed.
void VictusKeyboardControl::advance_phase() {
  const gint64 now_us = g_get_monotonic_time();
  if (preview_running) {
    preview_phase += (now_us - preview_last_frame_us) / 1000000.0 / effect_period(current_effect_speed);
    preview_phase -= std::floor(preview_phase);
  }
  preview_last_frame_us = now_us;
}

gboolean VictusKeyboardControl::on_preview_tick(gpointer data) {
  VictusKeyboardControl *self = static_cast<VictusKeyboardControl *>(data);

  self->advance_phase();
  const double phase = self->preview_phase;

  if (self->current_effect == "BREATHE") {
    const float level = static_cast<float>(
        0.15 + 0.85 * (0.5 - 0.5 * std::cos(2.0 * M_PI * phase)));
    const GdkRGBA &base = self->breathe_base;
    std::fill(self->shown_colors, self->shown_colors + kZones,
              GdkRGBA{base.red * level, base.green * level, base.blue * level, 1.0f});
  } else if (self->current_effect == "FLOW" && self->four_zones()) {
    for (int position = 0; position < kZones; position++)
      self->shown_colors[kFlowOrder[position]] =
          hsv_to_rgba(phase + static_cast<double>(position) / kZones, 1.0, 1.0);
  } else {
    std::fill(self->shown_colors, self->shown_colors + kZones,
              hsv_to_rgba(phase, 1.0, 1.0));
  }

  gtk_widget_queue_draw(self->keyboard_visual);
  return G_SOURCE_CONTINUE;
}
