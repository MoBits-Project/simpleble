#include <array>
#include <iostream>
#include <stdexcept>
#include <string>

#include <simpleble/Backend.h>
#include <simpleble/Config.h>

#include "BackendUtils.h"

namespace {
enum Kind { NewBluez, LegacyBluez, Plain, Dongl, KindCount };
std::array<unsigned, KindCount> factory_calls{};
std::array<unsigned, KindCount> constructions{};
bool reject_unselected = false;

void check(bool condition, const std::string& message) {
    if (!condition) throw std::runtime_error(message);
}

Kind selected_kind() {
    if constexpr (SIMPLEBLE_BACKEND_LINUX) {
        return SimpleBLE::Config::SimpleBluez::use_legacy_bluez_backend ? LegacyBluez : NewBluez;
    }
    return Plain;
}

const char* name(Kind kind) {
    switch (kind) {
        case NewBluez: return "new-bluez";
        case LegacyBluez: return "legacy-bluez";
        case Plain: return "plain";
        case Dongl: return "dongl";
        default: return "invalid";
    }
}

template <Kind K>
class FakeBackend : public SimpleBLE::BackendSingleton<FakeBackend<K>> {
    using Base = SimpleBLE::BackendSingleton<FakeBackend<K>>;

  public:
    explicit FakeBackend(typename Base::buildToken) {
        ++constructions[K];
        // Models an unused backend whose bus/agent initialization throws.
        if (reject_unselected && K != Dongl && K != selected_kind()) {
            throw std::runtime_error(std::string("unselected backend constructed: ") + name(K));
        }
    }

    std::vector<std::shared_ptr<SimpleBLE::AdapterBase>> adapters() override { return {}; }
    bool bluetooth_enabled() override { return true; }
    std::string identifier() const noexcept override { return name(K); }
    bool is_active() override {
        if constexpr (K == Dongl) return SimpleBLE::Config::Dongl::use_dongl_backend;
        return K == selected_kind();
    }
};

template <Kind K>
std::shared_ptr<SimpleBLE::BackendBase> factory() {
    ++factory_calls[K];
    return FakeBackend<K>::get();
}
}  // namespace

namespace SimpleBLE {
std::shared_ptr<BackendBase> BACKEND_LINUX() { return factory<NewBluez>(); }
std::shared_ptr<BackendBase> BACKEND_LINUX_LEGACY() { return factory<LegacyBluez>(); }
std::shared_ptr<BackendBase> BACKEND_PLAIN() { return factory<Plain>(); }
std::shared_ptr<BackendBase> BACKEND_DONGL() { return factory<Dongl>(); }
}  // namespace SimpleBLE

int main(int argc, char** argv) {
    try {
        check(argc >= 2, "missing backend selection");
        const std::string selection = argv[1];
        if (selection == "default") {
            check(SimpleBLE::Config::SimpleBluez::use_legacy_bluez_backend,
                  "production default must select legacy BlueZ");
        } else if (selection == "legacy" || selection == "new") {
            SimpleBLE::Config::SimpleBluez::use_legacy_bluez_backend = selection == "legacy";
        } else {
            throw std::runtime_error("unknown backend selection");
        }
        for (int i = 2; i < argc; ++i) {
            const std::string option = argv[i];
            if (option == "reject-unselected") {
                reject_unselected = true;
            } else if (option == "dongl") {
                SimpleBLE::Config::Dongl::use_dongl_backend = true;
            } else {
                throw std::runtime_error("unknown test option");
            }
        }

        const Kind selected = selected_kind();
        const bool dongl_enabled = SimpleBLE::Config::Dongl::use_dongl_backend;
        for (unsigned iteration = 1; iteration <= 3; ++iteration) {
            const auto backends = SimpleBLE::Backend::get_backends();
            check(backends.size() == (dongl_enabled ? 2u : 1u), "unexpected active backend count");
            check(backends.front().initialized(), "selected backend not initialized");
            auto backend = backends.front();
            check(backend.identifier() == name(selected), "wrong selected backend");
            check(backend.bluetooth_enabled(), "frontend did not delegate to selected backend");
            check(backend.adapters().empty(), "fake backend returned an adapter");
            if (dongl_enabled) {
                auto dongl = backends.back();
                check(dongl.identifier() == name(Dongl), "enabled Dongl backend was lost");
            }

            for (Kind kind : {NewBluez, LegacyBluez, Plain}) {
                check(factory_calls[kind] == (kind == selected ? iteration : 0u),
                      std::string("unexpected factory calls for ") + name(kind));
                check(constructions[kind] == (kind == selected ? 1u : 0u),
                      std::string("unexpected constructor calls for ") + name(kind));
            }
            check(constructions[Dongl] == 1, "Dongl singleton behavior changed");
        }
        std::cout << "PASS: only " << name(selected)
                  << " platform backend constructed across repeated enumeration\n";
        return 0;
    } catch (const std::exception& error) {
        std::cerr << "FAIL: " << error.what() << '\n';
        return 1;
    }
}
