// The two-fan commands as a client sends them, on a temporary board. Every
// command gets its own connection, which is closed right after the answer, so
// nothing here depends on the client staying around.

#define main victus_backend_main
#include "../src/main.cpp"
#undef main

#include "fake_board.hpp"

static std::string ask(const std::string &command)
{
    int ends[2];
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, ends) != 0) return "";
    handle_command(command, ends[0]);
    uint32_t length = 0;
    read_u32_le(ends[1], &length);
    std::string reply(length, '\0');
    read_all(ends[1], reply.data(), length);
    close(ends[0]);
    close(ends[1]);
    return reply;
}

static bool finished()
{
    return wait_for([] { return ask("GET_FAN_SPEEDS_RESULT") != "PENDING"; });
}

int main(int argc, char **argv)
{
    if (argc != 2) return 1;
    fs::path root = make_board();
    if (root.empty()) return 1;
    auto profile = root / "fan.conf";
    auto fan1 = [] { return read(board / "fan1_target"); };
    auto fan2 = [] { return read(board / "fan2_target"); };

    std::string scenario = argv[1];
    bool ok = expect(ask("SET_FAN_MODE AUTO") == "OK", "the board should start in AUTO");

    if (scenario == "invalid") {
        for (const char *command : {"SET_FAN_MODE MANUAL 4300", "SET_FAN_MODE MANUAL 4300 46x0",
                                    "SET_FAN_MODE MANUAL 4300 -1", "SET_FAN_MODE MANUAL 4300 4600 1",
                                    "SET_FAN_MODE MAX 4300 4600", "SET_FAN_SPEEDS 4300",
                                    "SET_FAN_SPEEDS 4300 4600 1", "SET_FAN_SPEEDS 4300 4600"})
            ok &= expect(ask(command).rfind("ERROR", 0) == 0, command);
        ok &= expect(ask("GET_FAN_MODE") == "AUTO", "a refused command must not change the mode");
        ok &= expect(ask("SET_FAN_MODE MANUAL") == "OK", "plain MANUAL should still work");
        ok &= expect(ask("SET_FAN_SPEEDS 4300 x") != "OK", "a bad fan 2 speed should be refused");
        ok &= expect(fan1() == "1700", "fan 1 must not be set when fan 2 is invalid");
    } else if (scenario == "failed-exit-better-auto") {
        ok &= expect(ask("SET_FAN_MODE BETTER_AUTO") == "OK", "Better Auto should start");
        ok &= expect(wait_for([&] { return fan1() != "1700"; }), "Better Auto should set fan 1");
        fs::rename(board / "pwm1_enable", root / "pwm1_enable");
        fs::create_directory(board / "pwm1_enable");
        ok &= expect(ask("SET_FAN_MODE MAX") != "OK", "MAX should fail");
        fs::remove(board / "pwm1_enable");
        fs::rename(root / "pwm1_enable", board / "pwm1_enable");
        ok &= expect(ask("GET_FAN_MODE") == "BETTER_AUTO", "the active mode should stay Better Auto");
        ok &= expect(wait_for([&] { return fan2() != "1700"; }),
                     "Better Auto should still control fan 2 after the failed switch");
        ok &= expect(ask("SET_FAN_MODE AUTO") == "OK", "a subsequent successful switch should work");
        ok &= expect(ask("GET_FAN_MODE") == "AUTO", "the old controller should release the fans");
    } else if (scenario == "rejected-fan1" || scenario == "rejected-fan2") {
        rejected_fan = scenario == "rejected-fan1" ? 1 : 2;
        auto reply = ask("SET_FAN_MODE MANUAL 4300 4600");
        ok &= expect((reply == "OK") == (rejected_fan == 2), "a failure of fan 1 should be in the answer");
        ok &= expect(finished(), "the operation should end");
        ok &= expect(ask("GET_FAN_SPEEDS_RESULT").rfind("ERROR", 0) == 0, "the failure should be reported");
        ok &= expect(ask("GET_FAN_MODE") == "AUTO", "an incomplete MANUAL should go back to the firmware");
        ok &= expect(read(profile) == "AUTO - -\n", "a failed MANUAL must not replace the saved profile");
    } else {
        ok &= expect(ask("SET_FAN_MODE MANUAL 4300 4600") == "OK", "MANUAL with both speeds should be accepted");
        ok &= expect(ask("GET_FAN_MODE") == "MANUAL" && fan1() == "4300", "mode and fan 1 should be set at once");
        ok &= expect(fan2() == "1700", "fan 2 should wait for the inter-fan gap");
        ok &= expect(read(profile) == "AUTO - -\n", "half an operation must not be saved");

        if (scenario == "client-gone") {
            ok &= expect(finished(), "the operation should end");
            ok &= expect(ask("GET_FAN_SPEEDS_RESULT") == "OK", "the operation should succeed");
            ok &= expect(fan2() == "4600", "fan 2 should follow by itself");
            ok &= expect(read(profile) == "MANUAL 4300 4600\n", "the complete profile should be saved");
        } else if (scenario == "mode-cycle") {
            ok &= expect(ask("SET_FAN_MODE AUTO") == "OK", "another client may choose AUTO");
            ok &= expect(ask("SET_FAN_MODE MANUAL") == "OK", "and then MANUAL again");
            ok &= expect(finished(), "the operation should end");
            usleep(500'000);
            ok &= expect(ask("GET_FAN_SPEEDS_RESULT") == "CANCELLED", "the old operation should be cancelled");
            ok &= expect(fan2() == "1700", "a target must not outlive its MANUAL session");
        } else if (scenario == "newer-pair") {
            ok &= expect(ask("SET_FAN_SPEEDS 3000 3200") == "OK", "newer speeds should be accepted");
            ok &= expect(finished(), "the operation should end");
            usleep(500'000);
            ok &= expect(fan1() == "3000" && fan2() == "3200", "the newer speeds should win");
            ok &= expect(read(profile) == "MANUAL 3000 3200\n", "the newer speeds should be saved");
        } else if (scenario == "rapid-pairs") {
            for (int i = 0; i < 40; ++i) {
                ok &= expect(ask("SET_FAN_SPEEDS " + std::to_string(3000 + i) + " " +
                                 std::to_string(3200 + i)) == "OK", "each replacement should be accepted");
            }
            ok &= expect(finished(), "the final pair should finish");
            ok &= expect(fan1() == "3039" && fan2() == "3239", "only the latest pair should take effect");
            ok &= expect(read(profile) == "MANUAL 3039 3239\n", "the latest pair should be saved");
        } else if (scenario == "shutdown-in-gap") {
            auto before = std::chrono::steady_clock::now();
            shutdown_fan_controller();
            ok &= expect(std::chrono::steady_clock::now() - before < std::chrono::seconds(3),
                         "shutdown should wake and join the fan 2 worker");
            ok &= expect(fan2() == "1700", "no target should be written after shutdown");
            ok &= expect(ask("GET_FAN_MODE") == "AUTO", "shutdown must not leave an incomplete MANUAL mode active");
            ok &= expect(read(profile) == "AUTO - -\n", "shutdown should leave the completed profile intact");
        } else if (scenario == "newer-fan1") {
            ok &= expect(ask("SET_FAN_SPEED 1 3000") == "OK", "another client may set fan 1 alone");
            ok &= expect(finished(), "the operation should end");
            ok &= expect(fan1() == "3000" && fan2() == "4600", "fan 2 should still get its target");
        } else if (scenario == "newer-fan2") {
            ok &= expect(ask("SET_FAN_SPEED 2 3000") == "OK", "another client may set fan 2 alone");
            ok &= expect(finished(), "the operation should end");
            usleep(500'000);
            ok &= expect(fan1() == "4300" && fan2() == "3000", "the newer fan 2 target should win");
            ok &= expect(read(profile) == "MANUAL 4300 3000\n", "the applied targets should be saved");
        } else if (scenario == "manual-again") {
            ok &= expect(ask("SET_FAN_MODE MANUAL") == "OK", "MANUAL may be chosen again");
            ok &= expect(finished(), "the operation should end");
            ok &= expect(fan2() == "4600", "choosing MANUAL again must not drop the fan 2 target");
        } else if (scenario == "failed-mode") {
            // A directory in place of the control file refuses the write.
            fs::rename(board / "pwm1_enable", root / "pwm1_enable");
            fs::create_directory(board / "pwm1_enable");
            ok &= expect(ask("SET_FAN_MODE MAX") != "OK", "MAX should fail");
            fs::remove(board / "pwm1_enable");
            fs::rename(root / "pwm1_enable", board / "pwm1_enable");
            ok &= expect(finished(), "the operation should end");
            ok &= expect(fan2() == "4600", "a failed mode change must not drop the accepted fan 2 target");
            ok &= expect(read(profile) == "MANUAL 4300 4600\n", "the complete profile should be saved");
        } else if (scenario == "failed-pair") {
            rejected_fan = 1;
            ok &= expect(ask("SET_FAN_SPEEDS 3000 3200") != "OK", "fan 1 should refuse the newer speed");
            rejected_fan = 0;
            ok &= expect(wait_for([&] { return fan2() != "1700"; }), "fan 2 should still be set");
            usleep(500'000);
            ok &= expect(fan1() == "4300" && fan2() == "4600", "the accepted speeds should stand");
            ok &= expect(ask("GET_FAN_MODE") == "MANUAL", "and MANUAL with them");
            ok &= expect(read(profile) == "MANUAL 4300 4600\n", "the complete profile should be saved");
        } else if (scenario == "failed-after-cycle") {
            ok &= expect(ask("SET_FAN_MODE AUTO") == "OK", "another client may choose AUTO");
            rejected_fan = 1;
            ok &= expect(ask("SET_FAN_MODE MANUAL 3000 3200") != "OK", "fan 1 should refuse the speed");
            ok &= expect(ask("GET_FAN_MODE") == "AUTO", "a cancelled operation must not keep MANUAL alive");
        } else if (scenario == "failed-newer-fan2") {
            ok &= expect(ask("SET_FAN_SPEEDS 3000 3200") == "OK", "newer speeds should be accepted");
            rejected_fan = 2;
            ok &= expect(finished(), "the operation should end");
            ok &= expect(ask("GET_FAN_MODE") == "AUTO", "neither may a replaced one");
        } else if (scenario == "manual-again-during-update" ||
                   scenario == "legacy-fan1-during-update" ||
                   scenario == "manual-again-after-failure") {
            ok &= expect(finished(), "the first pair should complete");
            ok &= expect(read(profile) == "MANUAL 4300 4600\n", "the first pair should be saved");
            if (scenario == "manual-again-after-failure")
                rejected_fan = 2;
            ok &= expect(ask("SET_FAN_SPEEDS 3000 3200") == "OK", "fan 1 should accept the new speed");
            if (scenario == "legacy-fan1-during-update") {
                ok &= expect(ask("SET_FAN_SPEED 1 3500") == "OK", "another client may change fan 1");
            } else if (scenario == "manual-again-after-failure") {
                ok &= expect(finished(), "the failed pair should finish");
                ok &= expect(ask("GET_FAN_SPEEDS_RESULT").rfind("ERROR", 0) == 0, "fan 2 should report failure");
                rejected_fan = 0;
                ok &= expect(ask("SET_FAN_MODE MANUAL") == "OK", "reselecting Manual should work");
            } else {
                ok &= expect(ask("SET_FAN_MODE MANUAL") == "OK", "reselecting Manual should work");
            }
            ok &= expect(read(profile) == "MANUAL 4300 4600\n", "a partial pair must not replace the saved profile");
            if (scenario != "manual-again-after-failure") {
                ok &= expect(finished(), "the second pair should finish");
                ok &= expect(ask("GET_FAN_SPEEDS_RESULT") == "OK", "fan 2 should succeed");
                auto expected = scenario == "legacy-fan1-during-update" ? "MANUAL 3500 3200\n" : "MANUAL 3000 3200\n";
                ok &= expect(read(profile) == expected, "the completed targets should be saved");
            } else {
                ok &= expect(ask("SET_FAN_SPEED 2 3200") == "OK", "an explicit fan-2 repair should work");
                ok &= expect(read(profile) == "MANUAL 3000 3200\n", "the repaired targets should be saved");
            }
        } else if (scenario == "rejected-later") {
            ok &= expect(finished(), "the first operation should end");
            rejected_fan = 2;
            ok &= expect(ask("SET_FAN_SPEEDS 3000 3200") == "OK", "fan 1 should accept the new speed");
            ok &= expect(read(profile) == "MANUAL 4300 4600\n", "no mixed pair may be saved during the gap");
            ok &= expect(finished(), "the operation should end");
            ok &= expect(ask("GET_FAN_SPEEDS_RESULT").rfind("ERROR", 0) == 0, "the failure should be reported");
            ok &= expect(ask("GET_FAN_MODE") == "MANUAL", "fans that both have a target stay in MANUAL");
            ok &= expect(read(profile) == "MANUAL 4300 4600\n", "the last complete profile should stay saved");
        } else {
            ok = false;
        }
    }

    shutdown_fan_controller();
    fs::remove_all(root);
    return ok ? 0 : 1;
}
