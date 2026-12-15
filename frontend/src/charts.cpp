#include <algorithm>
#include <cmath>
#include <cstdio>
#include <ctime>
#include <string>

#include "charts.hpp"

double history_clock() {
    timespec now = {};
    clock_gettime(CLOCK_BOOTTIME, &now);
    return static_cast<double>(now.tv_sec) + now.tv_nsec / 1e9;
}

SeriesHistory::SeriesHistory(double seconds) : seconds_(seconds) {}

void SeriesHistory::push(double time, double value, bool valid) {
    samples_.push_back({time, value, valid});
    while (samples_.front().time < time - seconds_)
        samples_.pop_front();
}

namespace {

// Ink colours, kept off the series hues: text never wears the series colour.
constexpr double kInk[3]      = {0.90, 0.93, 0.96};
constexpr double kInkMuted[3] = {0.58, 0.65, 0.74};
constexpr double kGridAlpha   = 0.16;
constexpr double kFontSize    = 11.0;

// Samples further apart than this many seconds are not joined by a line.
constexpr double kGapSeconds  = 10.0;

void set_ink(cairo_t *cr, const double rgb[3], double alpha = 1.0) {
    cairo_set_source_rgba(cr, rgb[0], rgb[1], rgb[2], alpha);
}

double text_width(cairo_t *cr, const std::string &text) {
    cairo_text_extents_t extents;
    cairo_text_extents(cr, text.c_str(), &extents);
    return extents.x_advance;
}

void draw_text(cairo_t *cr, double x, double y, const std::string &text) {
    cairo_move_to(cr, x, y);
    cairo_show_text(cr, text.c_str());
}

} // namespace

void auto_y_range(const std::vector<ChartSeries> &series, double min_span,
                  double step, double floor_value,
                  double *y_min, double *y_max)
{
    bool found = false;
    double lo = 0.0, hi = 0.0;

    for (const auto &entry : series) {
        if (entry.history == nullptr || !entry.visible)
            continue;
        for (const auto &sample : entry.history->samples()) {
            if (!sample.valid)
                continue;
            if (!found) {
                lo = hi = sample.value;
                found = true;
            } else {
                lo = std::min(lo, sample.value);
                hi = std::max(hi, sample.value);
            }
        }
    }

    if (!found) {
        *y_min = floor_value;
        *y_max = floor_value + min_span;
        return;
    }

    double pad = std::max((hi - lo) * 0.15, min_span * 0.15);
    lo -= pad;
    hi += pad;

    // Widen symmetrically rather than stretching one end, so a flat trace sits
    // in the middle of the plot instead of hugging an edge.
    double span = hi - lo;
    if (span < min_span) {
        double extra = (min_span - span) / 2.0;
        lo -= extra;
        hi += extra;
    }

    lo = std::floor(lo / step) * step;
    hi = std::ceil(hi / step) * step;
    lo = std::max(lo, floor_value);
    // An even number of steps, so the label in the middle is round as well.
    const long steps = std::max(1L, std::lround((hi - lo) / step));
    hi = lo + step * static_cast<double>(steps + steps % 2);

    *y_min = lo;
    *y_max = hi;
}

void draw_legend_key(cairo_t *cr, int width, int height, const double rgb[3], bool shown)
{
    cairo_set_source_rgb(cr, rgb[0], rgb[1], rgb[2]);
    cairo_set_line_width(cr, 1.5);
    cairo_arc(cr, width / 2.0, height / 2.0, std::min(width, height) / 2.0 - 1.5, 0, 2 * M_PI);
    if (shown)
        cairo_fill_preserve(cr);
    cairo_stroke(cr);
}

void draw_history_chart(cairo_t *cr, int width, int height,
                        const std::vector<ChartSeries> &series,
                        double y_min, double y_max,
                        double window_seconds, double now, double hover_x)
{
    // Axis labels on the left, name and value of each line on the right.
    const double plot_x = 40.0;
    const double plot_y = 9.0;
    const double plot_w = width - plot_x - 84.0;
    const double plot_h = height - plot_y - 20.0;
    if (series.empty() || y_max <= y_min || plot_w <= 8.0 || plot_h <= 8.0)
        return;

    auto to_x = [&](double time) {
        return plot_x + plot_w * (1.0 - (now - time) / window_seconds);
    };

    cairo_select_font_face(cr, "sans-serif", CAIRO_FONT_SLANT_NORMAL, CAIRO_FONT_WEIGHT_NORMAL);
    cairo_set_font_size(cr, kFontSize);
    char label[48];

    // Three lines, all labelled: top, middle and bottom of the range.
    cairo_set_line_width(cr, 1.0);
    for (int line = 0; line <= 2; line++) {
        const double y = plot_y + plot_h * line / 2.0;
        set_ink(cr, kInkMuted, kGridAlpha);
        cairo_move_to(cr, plot_x, std::round(y) + 0.5);
        cairo_line_to(cr, plot_x + plot_w, std::round(y) + 0.5);
        cairo_stroke(cr);

        std::snprintf(label, sizeof(label), "%.0f", y_max - (y_max - y_min) * line / 2.0);
        set_ink(cr, kInkMuted);
        draw_text(cr, plot_x - 8.0 - text_width(cr, label), y + 4.0, label);
    }

    const int minutes = static_cast<int>(std::lround(window_seconds / 60.0));
    // All series are sampled together, so one index is the same moment in each.
    const auto &moments = series.front().history->samples();
    size_t shown_index = moments.empty() ? 0 : moments.size() - 1;
    const bool hovering = !moments.empty() && hover_x >= to_x(moments.front().time) - 1.0 &&
                          hover_x >= plot_x && hover_x <= plot_x + plot_w;
    if (hovering) {
        for (size_t i = moments.size(); i-- > 0;) {
            if (std::abs(to_x(moments[i].time) - hover_x) < std::abs(to_x(moments[shown_index].time) - hover_x))
                shown_index = i;
        }
    }

    const double axis_y = plot_y + plot_h + 15.0;
    if (hovering) {
        // While reading a moment, the axis names just that moment.
        const double x = to_x(moments[shown_index].time);
        set_ink(cr, kInkMuted, 0.6);
        cairo_move_to(cr, std::round(x) + 0.5, plot_y);
        cairo_line_to(cr, std::round(x) + 0.5, plot_y + plot_h);
        cairo_stroke(cr);

        const int ago = static_cast<int>(std::lround(now - moments[shown_index].time));
        if (ago >= 60)
            std::snprintf(label, sizeof(label), "%d min %d s ago", ago / 60, ago % 60);
        else
            std::snprintf(label, sizeof(label), ago == 0 ? "now" : "%d s ago", ago);
        const double w = text_width(cr, label);
        set_ink(cr, kInk);
        draw_text(cr, std::clamp(x - w / 2.0, plot_x, std::max(plot_x, plot_x + plot_w - w)), axis_y, label);
    } else {
        set_ink(cr, kInkMuted);
        // Every second minute in a narrow window, where all of them collide.
        for (int tick = 0; tick <= 4; tick += plot_w < 260.0 ? 2 : 1) {
            if (tick == 4)
                std::snprintf(label, sizeof(label), "now");
            else
                std::snprintf(label, sizeof(label), "%d min ago", minutes * (4 - tick) / 4);
            const double w = text_width(cr, label);
            const double x = plot_x + plot_w * tick / 4.0 - w / 2.0;
            draw_text(cr, std::clamp(x, plot_x, std::max(plot_x, plot_x + plot_w - w)), axis_y, label);
        }
    }

    auto to_y = [&](double value) {
        return plot_y + plot_h - std::clamp((value - y_min) / (y_max - y_min), 0.0, 1.0) * plot_h;
    };

    struct EndLabel { const ChartSeries *series; double y, label_y; std::string text; };
    std::vector<EndLabel> ends;

    for (const auto &entry : series) {
        if (!entry.visible)
            continue;

        const auto &samples = entry.history->samples();

        cairo_set_source_rgb(cr, entry.r, entry.g, entry.b);
        cairo_set_line_width(cr, 2.0);
        cairo_set_line_join(cr, CAIRO_LINE_JOIN_ROUND);
        cairo_set_line_cap(cr, CAIRO_LINE_CAP_ROUND);

        // Invalid samples break the path so a gap stays a gap.
        bool drawing = false;
        for (size_t i = 0; i < samples.size(); i++) {
            if (!samples[i].valid || to_x(samples[i].time) < plot_x) {
                drawing = false;
                continue;
            }
            const double x = to_x(samples[i].time);
            if (drawing && samples[i].time - samples[i - 1].time <= kGapSeconds)
                cairo_line_to(cr, x, to_y(samples[i].value));
            else
                cairo_move_to(cr, x, to_y(samples[i].value));
            drawing = true;
        }
        cairo_stroke(cr);

        if (shown_index >= samples.size() || !samples[shown_index].valid ||
            to_x(samples[shown_index].time) < plot_x)
            continue;
        const double value = samples[shown_index].value;
        std::snprintf(label, sizeof(label), " %.0f%s", value, entry.unit.c_str());
        ends.push_back({&entry, to_y(value), to_y(value), entry.label + label});
    }

    // Labels keep the order of their lines and a line's height between them;
    // what does not fit at the bottom is pushed up again.
    std::sort(ends.begin(), ends.end(),
              [](const EndLabel &a, const EndLabel &b) { return a.y < b.y; });
    const double gap = kFontSize + 3.0;
    for (size_t i = 1; i < ends.size(); i++)
        ends[i].label_y = std::max(ends[i].label_y, ends[i - 1].label_y + gap);
    double limit = plot_y + plot_h;
    for (size_t i = ends.size(); i-- > 0; limit -= gap)
        ends[i].label_y = std::min(ends[i].label_y, limit);

    const double mark_x = moments.empty() ? plot_x : to_x(moments[shown_index].time);
    for (const EndLabel &end : ends) {
        cairo_set_source_rgb(cr, end.series->r, end.series->g, end.series->b);
        cairo_arc(cr, mark_x, end.y, 4.0, 0, 2 * M_PI);
        cairo_fill(cr);
        cairo_arc(cr, plot_x + plot_w + 13.0, end.label_y, 3.0, 0, 2 * M_PI);
        cairo_fill(cr);
        set_ink(cr, kInk);
        draw_text(cr, plot_x + plot_w + 21.0, end.label_y + 4.0, end.text);
    }
}
