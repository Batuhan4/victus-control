#pragma once

// Stands in for victus-backend on a socket in a temporary directory. It keeps
// the rules a client depends on; the gap between the fans is one second here.

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <map>
#include <mutex>
#include <sstream>
#include <string>
#include <sys/socket.h>
#include <sys/un.h>
#include <thread>
#include <unistd.h>
#include <vector>

class MockBackend
{
public:
    struct State {
        bool old = false;                  // does not know the two-fan commands
        std::string mode = "MANUAL";
        int fans[2] = {2000, 2000};
        std::string keyboard = "SINGLE_ZONE", effect = "STATIC 50", colour = "255 0 0", base = "255 0 0";
        int brightness = 255;
        std::map<std::string, std::string> fails;  // command prefix -> reply
        std::string hold;                          // answers to this prefix wait
        std::map<std::string, std::string> raw;    // command prefix -> bytes to send
        std::vector<std::string> log;
    };

    // Creates the directory, makes it the current one and listens there.
    MockBackend()
    {
        char directory[] = "/tmp/victus-frontend-test-XXXXXX";
        if (!mkdtemp(directory) || chdir(directory) != 0) abort();
        path = directory;
        sockaddr_un address = {};
        address.sun_family = AF_UNIX;
        strcpy(address.sun_path, "victus-test.sock");
        listener = socket(AF_UNIX, SOCK_STREAM, 0);
        if (bind(listener, reinterpret_cast<sockaddr *>(&address), sizeof(address)) != 0 ||
            listen(listener, 8) != 0) abort();
        std::thread([this] {
            for (;;) {
                int client = accept(listener, nullptr, nullptr);
                if (client < 0) return;
                std::thread(&MockBackend::serve, this, client).detach();
            }
        }).detach();
    }

    void clean_up()
    {
        std::error_code ignored;
        std::filesystem::remove_all(path, ignored);
    }

    template <typename F> auto with(F f)
    {
        std::lock_guard<std::mutex> lock(mutex);
        return f(state);
    }

    void hold(const std::string &prefix)
    {
        with([&](State &s) { s.hold = prefix; });
        changed.notify_all();
    }
    void release() { hold(""); }

    bool seen(const std::string &prefix)
    {
        return with([&](State &s) {
            return std::any_of(s.log.begin(), s.log.end(),
                               [&](const std::string &line) { return starts(line, prefix); });
        });
    }

    // As if another program had sent it.
    std::string other(const std::string &line)
    {
        std::unique_lock<std::mutex> lock(mutex);
        return answer(line, lock);
    }

private:
    using Clock = std::chrono::steady_clock;
    static constexpr std::chrono::seconds kGap{1};

    static bool starts(const std::string &line, const std::string &prefix) { return line.rfind(prefix, 0) == 0; }

    std::string set_fan1(int rpm)
    {
        if (state.mode != "MANUAL") return "ERROR: Manual fan mode is no longer active";
        if (state.fails.count("fan1")) return state.fails["fan1"];
        state.fans[0] = target = rpm;
        fan1_at = Clock::now();
        return "OK";
    }

    std::string set_fan2(int rpm, int session, int request, std::unique_lock<std::mutex> &lock)
    {
        while (session == generation && Clock::now() < fan1_at + kGap)
            changed.wait_until(lock, fan1_at + kGap);
        if (state.mode != "MANUAL" || session != generation) return "ERROR: Manual fan mode is no longer active";
        if (request < accepted) return "ERROR: Replaced by a newer fan speed";
        if (state.fails.count("fan2")) return state.fails["fan2"];
        accepted = request;
        state.fans[1] = rpm;
        return "OK";
    }

    std::string set_pair(int fan1, int fan2)
    {
        result = set_fan1(fan1);
        if (result != "OK") return result;
        accepted = ++requests;
        result = "PENDING";
        std::thread([this, fan2, session = generation, request = accepted] {
            std::unique_lock<std::mutex> lock(mutex);
            auto reply = set_fan2(fan2, session, request, lock);
            result = reply == "OK" || reply == state.fails["fan2"] ? reply : "CANCELLED";
        }).detach();
        return "OK";
    }

    std::string answer(const std::string &line, std::unique_lock<std::mutex> &lock)
    {
        for (const auto &[prefix, reply] : state.fails)
            if (starts(line, prefix)) return reply;

        std::istringstream words(line);
        std::string command, a, b, c;
        words >> command >> a >> b >> c;
        if (command == "SET_FAN_MODE") {
            if (!b.empty() && state.old) return "ERROR: Invalid fan mode: " + a + "_" + b + "_" + c;
            if (a != "MANUAL" || state.mode != "MANUAL") generation++;
            if (a != state.mode) target = 0;
            state.mode = a;
            changed.notify_all();
            return c.empty() ? "OK" : set_pair(std::stoi(b), std::stoi(c));
        }
        if (command == "SET_FAN_SPEEDS" && !state.old) return set_pair(std::stoi(a), std::stoi(b));
        if (command == "GET_FAN_SPEEDS_RESULT" && !state.old) return result;
        if (command == "SET_FAN_SPEED")
            return a == "1" ? set_fan1(std::stoi(b)) : set_fan2(std::stoi(b), generation, ++requests, lock);
        if (command == "GET_FAN_SPEED") return std::to_string(state.fans[a == "2"]);
        if (command == "GET_FAN_MODE") return state.mode;
        if (command == "GET_FAN_TARGET_SUPPORT") return "SUPPORTED";
        if (command == "GET_MANUAL_FAN_TARGET") return target ? std::to_string(target) : "ERROR: No active manual target";
        if (command == "GET_CPU_TEMP" || command == "GET_GPU_TEMP") return "50";
        if (command == "GET_KEYBOARD_TYPE") return state.keyboard;
        if (command == "GET_KEYBOARD_COLOR" || command == "GET_KEYBOARD_ZONE_COLOR") return state.colour;
        if (command == "GET_KBD_BRIGHTNESS") return std::to_string(state.brightness);
        if (command == "SET_KBD_BRIGHTNESS") { state.brightness = std::stoi(a); return "OK"; }
        if (command == "GET_KBD_EFFECT") return state.effect;
        if (command == "GET_KBD_EFFECT_COLOR" && !state.old) return state.base;
        if (command == "SET_KBD_EFFECT") {
            if (a == "BREATHE") state.base = state.colour;
            state.effect = a + " " + b;
            return "OK";
        }
        return "ERROR: Unknown command";
    }

    void serve(int client)
    {
        for (;;) {
            unsigned char head[4];
            if (recv(client, head, 4, MSG_WAITALL) != 4) break;
            std::string line(head[0] | head[1] << 8, '\0');
            if (recv(client, line.data(), line.size(), MSG_WAITALL) != static_cast<ssize_t>(line.size())) break;

            std::string bytes;
            bool last = false;
            {
                std::unique_lock<std::mutex> lock(mutex);
                state.log.push_back(line);
                std::string reply = answer(line, lock);
                changed.wait(lock, [&] { return state.hold.empty() || !starts(line, state.hold); });
                const uint32_t length = static_cast<uint32_t>(reply.size());
                bytes.assign(reinterpret_cast<const char *>(&length), 4);
                bytes += reply;
                for (const auto &[prefix, instead] : state.raw)
                    if (starts(line, prefix)) { bytes = instead; last = true; }
            }
            // One byte at a time: a reply may arrive in any number of pieces.
            for (char byte : bytes)
                if (send(client, &byte, 1, MSG_NOSIGNAL) != 1) last = true;
            if (last) break;
        }
        close(client);
    }

    std::string path;
    int listener = -1;
    std::mutex mutex;
    std::condition_variable changed;
    State state;
    int target = 0, generation = 0, requests = 0, accepted = 0;
    std::string result = "OK";
    Clock::time_point fan1_at{};
};
