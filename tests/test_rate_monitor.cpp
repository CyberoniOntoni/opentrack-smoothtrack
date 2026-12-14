// Host test for tracker-smoothtrack/rate_monitor.hpp:
//   c++ -std=c++17 -I tracker-smoothtrack tests/test_rate_monitor.cpp -o t && ./t

#include "rate_monitor.hpp"

#include <cstdio>
#include <string>
#include <vector>

static int failures;

static void expect(bool ok, const char* what)
{
    if (!ok)
    {
        std::fprintf(stderr, "FAIL: %s\n", what);
        failures++;
    }
}

static bool contains(const std::string& s, const char* part)
{
    return s.find(part) != std::string::npos;
}

int main()
{
    // healthy 60 Hz stream for 10 minutes: not a single line
    {
        rate_monitor m;
        std::vector<std::string> out;
        m.start(0);
        for (std::int64_t t = 16; t <= 600000; t += 16)
            m.sample(t, out);
        expect(out.empty(), "healthy stream logs nothing");
    }

    // low rate (10 Hz): one summary per minute, nothing else
    {
        rate_monitor m;
        std::vector<std::string> out;
        m.start(0);
        for (std::int64_t t = 100; t <= 180000; t += 100)
            m.sample(t, out);
        expect(out.size() == 3, "low rate gives one summary a minute");
        expect(!out.empty() && contains(out[0], "10.0/s"), "summary shows the rate");
    }

    // many gaps close together: gap lines capped to one per 10 s, plus summaries
    {
        rate_monitor m;
        std::vector<std::string> out;
        m.start(0);
        std::int64_t t = 0;
        // 60 Hz with a 300 ms gap every second, for 60 s
        while (t < 60000)
        {
            for (int i = 0; i < 40; i++)
            {
                t += 16;
                m.sample(t, out);
            }
            t += 300;
            m.sample(t, out);
        }
        std::size_t gap_lines = 0, summaries = 0;
        for (auto& s : out)
        {
            if (contains(s, "no data for"))
                gap_lines++;
            if (contains(s, "last "))
                summaries++;
        }
        expect(gap_lines >= 5 && gap_lines <= 7, "gap lines capped to about one per 10 s");
        expect(summaries == 1, "one summary for the minute with gaps");
        bool counted = false;
        for (auto& s : out)
            if (contains(s, "earlier gaps not shown"))
                counted = true;
        expect(counted, "skipped gaps are counted");
    }

    // invalid samples trigger the summary even at a good rate
    {
        rate_monitor m;
        std::vector<std::string> out;
        m.start(0);
        for (std::int64_t t = 16; t <= 61000; t += 16)
        {
            if (t == 1600)
                m.invalid(t, out);
            m.sample(t, out);
        }
        expect(out.size() == 1 && contains(out[0], "1 invalid samples dropped"),
               "invalid samples are reported in the summary");
    }

    // no data at all: tick still closes the window with a 0/s summary
    {
        rate_monitor m;
        std::vector<std::string> out;
        m.start(0);
        for (std::int64_t t = 100; t <= 60000; t += 100)
            m.tick(t, out);
        expect(out.size() == 2 && contains(out[0], "waiting for the phone") && contains(out[1], "0 samples"),
               "silent minute is reported, after one waiting line");
    }

    // a phone that starts sending a second after connecting is not a gap
    {
        rate_monitor m;
        std::vector<std::string> out;
        m.start(0);
        for (std::int64_t t = 1000; t <= 50000; t += 16)
            m.sample(t, out);
        expect(out.empty(), "late first sample is not reported as a gap");
    }

    // data stops while connected: one stale line, then the gap line on resume
    {
        rate_monitor m;
        std::vector<std::string> out;
        m.start(0);
        std::int64_t t = 0;
        for (; t <= 5000; t += 16)
            m.sample(t, out);
        for (std::int64_t u = t; u <= t + 8000; u += 100)
            m.tick(u, out);
        m.sample(t + 8016, out);
        std::size_t stale = 0, gaps = 0;
        for (auto& s : out)
        {
            if (contains(s, "waiting for the phone"))
                stale++;
            if (contains(s, "no data for 80"))
                gaps++;
        }
        expect(stale == 1, "one stale line while data is stopped");
        expect(gaps == 1, "gap line when data resumes");
    }

    // stale lines are capped too when data stops and starts every few seconds
    {
        rate_monitor m;
        std::vector<std::string> out;
        m.start(0);
        std::int64_t t = 0;
        for (int round = 0; round < 10; round++)
        {
            for (int i = 0; i < 20; i++)
                m.sample(t += 16, out);
            for (int i = 0; i < 25; i++)
                m.tick(t += 100, out);
        }
        std::size_t stale = 0;
        for (auto& s : out)
            if (contains(s, "waiting for the phone"))
                stale++;
        expect(stale >= 3 && stale <= 4, "stale lines at most every 10 s");
    }

    // a link that keeps dropping: resume() after each reconnect keeps the caps
    {
        rate_monitor m;
        std::vector<std::string> out;
        m.start(0);
        std::int64_t t = 0;
        for (int round = 0; round < 10; round++)
        {
            m.resume(t);
            for (int i = 0; i < 20; i++)
                m.sample(t += 16, out);
            for (int i = 0; i < 25; i++)
                m.tick(t += 100, out);
            t += 500; // reconnecting
        }
        std::size_t stale = 0, gaps = 0;
        for (auto& s : out)
        {
            if (contains(s, "waiting for the phone"))
                stale++;
            if (contains(s, "no data for") && !contains(s, "waiting"))
                gaps++;
        }
        expect(stale >= 3 && stale <= 4, "stale lines stay capped across reconnects");
        expect(gaps == 0, "first sample after a reconnect isn't a gap");
    }

    // resume() before start() starts the monitor
    {
        rate_monitor m;
        std::vector<std::string> out;
        m.resume(1000);
        m.sample(1500, out);
        expect(out.empty(), "resume() on a fresh monitor works like start()");
    }

    // no data at all after connecting: the waiting line still shows, once
    {
        rate_monitor m;
        std::vector<std::string> out;
        m.start(0);
        for (std::int64_t t = 100; t <= 5000; t += 100)
            m.tick(t, out);
        std::size_t stale = 0;
        for (auto& s : out)
            if (contains(s, "waiting for the phone"))
                stale++;
        expect(stale == 1, "waiting line when no data comes after connecting");
        m.sample(5100, out);
        bool gap = false;
        for (auto& s : out)
            if (contains(s, "no data for") && !contains(s, "waiting"))
                gap = true;
        expect(!gap, "first sample after a quiet start isn't a gap");
    }

    // line_limiter: first line through, the next ones held back and counted
    {
        line_limiter lim(10000);
        std::vector<std::string> out;
        lim.push(0, "lost", out);
        lim.push(1000, "lost", out);
        lim.push(2000, "lost", out);
        lim.push(12000, "lost", out);
        expect(out.size() == 2, "limiter lets one line per interval through");
        expect(out.size() == 2 && contains(out[1], "2 similar lines not shown"),
               "limiter counts held back lines");
    }

    if (failures == 0)
        std::puts("rate_monitor: all tests passed");
    return failures == 0 ? 0 : 1;
}
