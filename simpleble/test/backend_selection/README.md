# Backend selection regression tests

These tests compile the production `Backend.cpp`, `Config.cpp`, and backend
singleton helper with fake factories. They require CMake and a C++17 compiler;
they never load a Bluetooth backend, open D-Bus, or access hardware.

From the SimpleBLE repository root:

```sh
cmake -S simpleble/test/backend_selection -B /tmp/simpleble-backend-selection -DCMAKE_BUILD_TYPE=Release
cmake --build /tmp/simpleble-backend-selection --parallel 2
ctest --test-dir /tmp/simpleble-backend-selection --output-on-failure
```

The Linux cases verify default legacy selection, explicit legacy/new selection,
zero factory/constructor calls to the unused implementation, tolerance of an
unused implementation that would throw during initialization, singleton reuse
across repeated enumeration, and optional Dongl enumeration. Plain-backend cases
verify that Linux configuration does not initialize a Linux implementation on
another backend. Every case runs in a separate process because SimpleBLE config
must be set before its first use.

The previous frontend constructed both BlueZ singletons before filtering with
`is_active()`. Both constructors initialized a D-Bus connection and started an
agent/event thread, even when only one backend was selected. Checking the list
of returned backends alone would miss that regression; these tests also check
constructor and factory side effects. To test a saved pre-fix frontend, configure
a separate build with `-DBACKEND_SELECTION_SOURCE=/absolute/path/to/Backend.cpp`.

These tests establish frontend selection behavior. They do not validate BlueZ
authentication, GATT service discovery, notification subscriptions, or EVT5
hardware connectivity.

On Linux, an existing `libsimpleble.a` can additionally check both actual Agent
implementations, without connecting to D-Bus. Configure with
`-DSIMPLEBLE_AGENT_TEST_LIBRARY=/absolute/path/to/libsimpleble.a`; this requires
the usual D-Bus development headers and pkg-config. Two additional tests construct
each agent in differently prefilled storage, verify the deterministic
`KeyboardDisplay` default, and verify all explicit capability settings. This
matches [BlueZ's fallback for an unspecified capability](https://bluez.readthedocs.io/en/latest/agent-api/)
without changing pairing policy to `NoInputNoOutput`.
