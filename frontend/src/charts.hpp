#ifndef VICTUS_CHARTS_HPP
#define VICTUS_CHARTS_HPP

#include <cairo.h>
#include <deque>
#include <string>
#include <vector>

// Rolling telemetry history and the line charts that draw it.
//
// Every unit gets its own small chart, and all of them share one time axis. Two
// units in one plot need two y scales, and then where the lines cross is an
// accident of the scaling that reads as a relationship.

// Seconds on a clock that also runs while the laptop sleeps, so a sample taken
// before is not drawn as if it were recent.
double history_clock();

// One series' samples of the last `seconds`, oldest first.
class SeriesHistory {
public:
    explicit SeriesHistory(double seconds);

    void push(double time, double value, bool valid);

    // Invalid samples (sensor absent, GPU asleep) leave a gap rather than a
    // line dropping to zero, which would read as a real measurement.
    struct Sample {
        double time;
        double value;
        bool valid;
    };
    const std::deque<Sample> &samples() const { return samples_; }

private:
    std::deque<Sample> samples_;
    double seconds_;
};

struct ChartSeries {
    const SeriesHistory *history;
    std::string label;
    double r, g, b;   // categorical colour, validated for CVD separation
    bool visible = true;

    std::string unit;
};

// Draws one chart: a recessive grid with round labels, 2px lines, and at the
// right edge the name and latest value of each line. While the pointer is over
// the charts (`hover_x` >= 0, in pixels) a cursor marks that moment and the
// labels give the values it had then.
//
// The right edge is `now`, and every sample is drawn at the time it was taken.
// A backend that answered late leaves a gap rather than squeezing the axis.
// Every chart uses the same margins and the same window, so a column is the
// same instant in all of them.
void draw_history_chart(cairo_t *cr, int width, int height,
                        const std::vector<ChartSeries> &series,
                        double y_min, double y_max,
                        double window_seconds, double now, double hover_x);

// The mark beside a line's name: filled while the line is shown, hollow when
// it is hidden.
void draw_legend_key(cairo_t *cr, int width, int height, const double rgb[3], bool shown);

// Fits the y range to the visible data instead of anchoring at zero: a fan
// sitting at 5300 of 6000 RPM draws as a flat line on a zero-based axis, which
// hides exactly the variation the chart exists to show. Guards against the
// opposite failure too - `min_span` keeps a steady reading from being magnified
// into dramatic noise, and the bounds snap to multiples of `step` so the axis
// labels stay round. Both ends are labelled, so a non-zero baseline is visible
// rather than implied.
void auto_y_range(const std::vector<ChartSeries> &series, double min_span,
                  double step, double floor_value,
                  double *y_min, double *y_max);

#endif // VICTUS_CHARTS_HPP
