# Manufacturer data C-wrapper regression

Run without BLE hardware, SimpleBLE linking or a complete library build:

```sh
python3 simplecble/test/manufacturer_data/run.py --sanitize
```

The runner extracts the **actual current** `simpleble_peripheral_manufacturer_data_get` function from `simplecble/src/peripheral.cpp`, compiles it with the real public output struct, and fakes only the C++ peripheral's manufacturer-data provider. Tests cover lengths 0/13/27, rejection of 28/255 before output mutation, surrounding canaries, null arguments, invalid indices, provider exceptions, and selecting a valid second entry after an oversized unrelated first entry.

To reproduce a known vulnerable baseline safely, save its complete `peripheral.cpp` to a temporary file and run:

```sh
python3 simplecble/test/manufacturer_data/run.py --source /tmp/old-peripheral.cpp --monitor-copy
```

That command is expected to fail for the old implementation. The test-only copy monitor blocks oversized writes while recording the attempt, so the rejection regression can be demonstrated without performing an out-of-bounds copy. The regular current-source run uses real `memcpy`; no production implementation is copied into the test or changed by the runner.
