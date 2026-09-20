#include <array>
#include <iostream>
#include <memory>
#include <new>
#include <stdexcept>
#include <string>
#include <utility>

#include <simplebluez/standard/Agent.h>
#include <simplebluezlegacy/Agent.h>

template <typename Agent>
void check_agent() {
    // Different prior storage contents expose missing member initialization.
    for (unsigned char pattern : {0x00, 0x55, 0xff}) {
        alignas(Agent) std::array<unsigned char, sizeof(Agent)> storage;
        storage.fill(pattern);
        auto destroy = [](Agent* agent) { agent->~Agent(); };
        std::unique_ptr<Agent, decltype(destroy)> agent(
            new (storage.data()) Agent(nullptr, "org.bluez", "/test_agent"), destroy);
        if (agent->capabilities() != "KeyboardDisplay") {
            throw std::runtime_error("agent default depends on uninitialized storage");
        }

        using Capability = typename Agent::Capabilities;
        const std::array<std::pair<Capability, const char*>, 5> cases{{
            {Agent::DisplayOnly, "DisplayOnly"},
            {Agent::DisplayYesNo, "DisplayYesNo"},
            {Agent::KeyboardOnly, "KeyboardOnly"},
            {Agent::NoInputNoOutput, "NoInputNoOutput"},
            {Agent::KeyboardDisplay, "KeyboardDisplay"},
        }};
        for (const auto& test : cases) {
            agent->set_capabilities(test.first);
            if (agent->capabilities() != test.second) {
                throw std::runtime_error("explicit capability setting no longer works");
            }
        }
    }
}

int main(int argc, char** argv) {
    try {
        if (argc != 2) throw std::runtime_error("expected new or legacy");
        const std::string selection = argv[1];
        if (selection == "new") {
            check_agent<SimpleBluez::Agent>();
        } else if (selection == "legacy") {
            check_agent<SimpleBluezLegacy::Agent>();
        } else {
            throw std::runtime_error("unknown agent implementation");
        }
        std::cout << "PASS: deterministic agent default and explicit capabilities; no D-Bus connection\n";
        return 0;
    } catch (const std::exception& error) {
        std::cerr << "FAIL: " << error.what() << '\n';
        return 1;
    }
}
