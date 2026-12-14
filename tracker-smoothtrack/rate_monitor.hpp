/* Copyright (c) 2026 CyberoniOntoni
 *
 * Permission to use, copy, modify, and/or distribute this
 * software for any purpose with or without fee is hereby granted,
 * provided that the above copyright notice and this permission
 * notice appear in all copies.
 */

#pragma once

// Watches the SmoothTrack sample stream and produces a few log lines, only
// when something is wrong: a summary every 60 s if the rate was low, samples
// were dropped or there were gaps, and a line for a gap longer than 200 ms at
// most every 10 s, counting the gaps it didn't report. Nothing is logged per
// sample, and when everything works nothing is logged at all.
//
// No Qt here, so it can be unit tested on its own. Times are milliseconds
// from any monotonic clock.

#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>

class rate_monitor
{
public:
    static constexpr std::int64_t window_ms = 60000;
    static constexpr std::int64_t gap_ms = 200;
    static constexpr std::int64_t gap_line_interval_ms = 10000;
    static constexpr double low_rate_hz = 20.0;
    static constexpr std::int64_t stale_ms = 2000;

    void start(std::int64_t now)
    {
        window_start = now;
        last_sample = now;
        last_gap_line = now - gap_line_interval_ms;
        reset_window();
        gaps_not_reported = 0;
        have_sample = false;
        stale_reported = false;
        last_stale_line = now - gap_line_interval_ms;
        started = true;
    }

    // after a reconnect: the wait for the first sample isn't a gap, but the
    // line limits and the current window carry on, so a link that keeps
    // dropping can't log more and still shows up in the window summary
    void resume(std::int64_t now)
    {
        if (!started)
        {
            start(now);
            return;
        }
        last_sample = now;
        have_sample = false;
        stale_reported = false;
    }

    // a valid pose arrived
    void sample(std::int64_t now, std::vector<std::string>& out)
    {
        if (!started)
            start(now);

        // the wait for the first sample after connecting isn't a gap in the stream
        const std::int64_t gap = now - last_sample;
        if (have_sample && gap > gap_ms)
            note_gap(now, gap, out);

        have_sample = true;
        stale_reported = false;
        last_sample = now;
        samples++;
        tick(now, out);
    }

    // a pose was dropped as invalid (NaN or infinite)
    void invalid(std::int64_t now, std::vector<std::string>& out)
    {
        if (!started)
            start(now);
        invalid_samples++;
        tick(now, out);
    }

    // call regularly, also when no data comes in, so a quiet window still closes
    void tick(std::int64_t now, std::vector<std::string>& out)
    {
        if (!started)
            return;

        // no data for 2 s while connected (app paused or not started yet,
        // phone locked): say so once, at most every 10 s; the gap line
        // follows when data resumes
        if (!stale_reported && now - last_sample > stale_ms)
        {
            stale_reported = true;
            if (now - last_stale_line >= gap_line_interval_ms)
            {
                last_stale_line = now;
                out.emplace_back("smoothtrack: no data for 2 s, waiting for the phone");
            }
        }

        if (now - window_start < window_ms)
            return;

        const double secs = double(now - window_start) / 1000.0;
        const double rate = secs > 0 ? double(samples) / secs : 0;

        if (rate < low_rate_hz || window_gaps > 0 || invalid_samples > 0)
        {
            char buf[256];
            std::snprintf(buf, sizeof(buf),
                          "smoothtrack: last %.0f s: %lld samples, %.1f/s, "
                          "%lld gaps over %lld ms (longest %lld ms), %lld invalid samples dropped",
                          secs, (long long)samples, rate,
                          (long long)window_gaps, (long long)gap_ms,
                          (long long)longest_gap, (long long)invalid_samples);
            out.emplace_back(buf);
        }

        window_start = now;
        reset_window();
    }

private:
    void note_gap(std::int64_t now, std::int64_t gap, std::vector<std::string>& out)
    {
        window_gaps++;
        if (gap > longest_gap)
            longest_gap = gap;

        if (now - last_gap_line < gap_line_interval_ms)
        {
            gaps_not_reported++;
            return;
        }

        char buf[160];
        if (gaps_not_reported > 0)
            std::snprintf(buf, sizeof(buf),
                          "smoothtrack: no data for %lld ms (%lld earlier gaps not shown)",
                          (long long)gap, (long long)gaps_not_reported);
        else
            std::snprintf(buf, sizeof(buf), "smoothtrack: no data for %lld ms", (long long)gap);
        out.emplace_back(buf);

        last_gap_line = now;
        gaps_not_reported = 0;
    }

    void reset_window()
    {
        samples = 0;
        invalid_samples = 0;
        window_gaps = 0;
        longest_gap = 0;
    }

    bool started = false;
    bool have_sample = false;
    bool stale_reported = false;
    std::int64_t last_stale_line = 0;
    std::int64_t window_start = 0;
    std::int64_t last_sample = 0;
    std::int64_t last_gap_line = 0;
    std::int64_t samples = 0;
    std::int64_t invalid_samples = 0;
    std::int64_t window_gaps = 0;
    std::int64_t longest_gap = 0;
    std::int64_t gaps_not_reported = 0;
};

// Lets a kind of log line through at most once per interval and counts the
// ones it held back, so a flapping connection can't flood the log.
class line_limiter
{
public:
    explicit line_limiter(std::int64_t interval_ms) : interval(interval_ms) {}

    // returns whether the line went out
    bool push(std::int64_t now, const std::string& line, std::vector<std::string>& out)
    {
        if (have_last && now - last < interval)
        {
            held_back++;
            return false;
        }
        if (held_back > 0)
            out.push_back(line + " (" + std::to_string(held_back) + " similar lines not shown)");
        else
            out.push_back(line);
        have_last = true;
        last = now;
        held_back = 0;
        return true;
    }

private:
    std::int64_t interval;
    std::int64_t last = 0;
    std::int64_t held_back = 0;
    bool have_last = false;
};
