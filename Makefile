# Thin Unix convenience wrapper around CMake presets.
# Windows users should run cmake --preset win-msvc-debug directly (no GNU Make required).

PRESET ?= linux-gcc-debug
BUILD_DIR := build/$(PRESET)
PYTHON ?= python3

.PHONY: configure build test demo clean

configure:
	cmake --preset $(PRESET)

build: configure
	cmake --build --preset $(PRESET)

test: build
	ctest --preset $(PRESET)
	$(PYTHON) -m unittest discover -s tests -p "test_*.py" -v

demo: build
	$(PYTHON) tools/report.py --cli $(BUILD_DIR)/replayfold --out docs/index.html

clean:
	rm -rf $(BUILD_DIR)
