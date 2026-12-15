// The chart draws a sample at the time it was taken, however late the next one
// came. Drawn on an image, no display needed.

#include "charts.hpp"

#include <iostream>

static bool expect(bool condition, const char *message)
{
    if (!condition) std::cerr << "FAILED: " << message << '\n';
    return condition;
}

int main()
{
    constexpr int kWidth = 364, kHeight = 118;   // leaves a plot of 240 px, one per second
    bool ok = true;

    // Four seconds of readings, two minutes without an answer, four seconds more.
    SeriesHistory history(240.0);
    for (double time : {1000.0, 1002.0, 1004.0, 1120.0, 1122.0, 1124.0})
        history.push(time, 50.0, true);

    cairo_surface_t *surface = cairo_image_surface_create(CAIRO_FORMAT_RGB24, kWidth, kHeight);
    cairo_t *cr = cairo_create(surface);
    ChartSeries series;
    series.history = &history;
    series.r = 1.0;
    series.g = series.b = 0.0;
    // The last reading is 30 s old by now.
    draw_history_chart(cr, kWidth, kHeight, {series}, 40.0, 60.0, 240.0, 1154.0, -1.0);
    cairo_destroy(cr);
    cairo_surface_flush(surface);

    auto drawn = [&](int seconds_ago) {
        const int x = 40 + 240 - seconds_ago;
        const unsigned char *data = cairo_image_surface_get_data(surface);
        const int stride = cairo_image_surface_get_stride(surface);
        for (int y = 9; y < 98; y++) {
            const unsigned char *pixel = data + y * stride + x * 4;
            if (pixel[2] > 150 && pixel[1] < 90) return true;
        }
        return false;
    };
    ok &= expect(drawn(152), "the readings before the pause belong two and a half minutes back");
    ok &= expect(drawn(32), "the readings after it half a minute back");
    ok &= expect(!drawn(90), "the pause is a gap, not a line");
    ok &= expect(!drawn(5), "and nothing is known about the last seconds");
    cairo_surface_destroy(surface);

    history.push(1300.0, 50.0, true);
    ok &= expect(history.samples().size() == 4, "readings older than the window are dropped");
    return ok ? 0 : 1;
}
