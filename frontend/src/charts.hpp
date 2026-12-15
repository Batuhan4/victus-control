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

// One series' samples, oldest first, capped at capacity.
class SeriesHistory {
public:
    explicit SeriesHistory(size_t capacity);

    void push(double value, bool valid);

    size_t capacity() const { return capacity_; }

    // Invalid samples (sensor absent, GPU asleep) leave a gap rather than a
    // line dropping to zero, which would read as a real measurement.
    struct Sample {
        double value;
        bool valid;
    };
    const std::deque<Sample> &samples() const { return samples_; }

private:
    std::deque<Sample> samples_;
    size_t capacity_;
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
// Every chart uses the same margins and the same sample window, so a column is
// the same instant in all of them.
void draw_history_chart(cairo_t *cr, int width, int height,
                        const std::vector<ChartSeries> &series,
                        double y_min, double y_max,
                        double window_seconds, double hover_x);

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
