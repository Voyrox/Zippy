BUILD_DIR ?= build
PREFIX ?= /usr/local
CMAKE ?= cmake
CTEST ?= ctest
CMAKE_BUILD_TYPE ?= Release
ARGS ?=

.PHONY: build test run install clean help

build:
	$(CMAKE) -DBUILD_DIR=$(BUILD_DIR) -DSOURCE_DIR=$(CURDIR) -P cmake/prepare_build.cmake
	$(CMAKE) -S . -B $(BUILD_DIR) -DCMAKE_BUILD_TYPE=$(CMAKE_BUILD_TYPE) $(CMAKE_TEST_OPTIONS)
	$(CMAKE) --build $(BUILD_DIR)

test: CMAKE_TEST_OPTIONS = -DBUILD_TESTING=ON
test: build
	cd "$(BUILD_DIR)" && $(CTEST) --output-on-failure -C "$(CMAKE_BUILD_TYPE)"

run: build
	$(BUILD_DIR)/zippy $(ARGS)

install: build
	install -d $(PREFIX)/bin
	install $(BUILD_DIR)/zippy $(PREFIX)/bin/zippy
	@echo "Installed to $(PREFIX)/bin/zippy"
	@echo "Add to PATH (bash): export PATH=\"$(PREFIX)/bin:\$$PATH\""

clean:
	rm -rf $(BUILD_DIR)

help:
	@echo "Targets:"
	@echo "  build           Configure and build the C++ project"
	@echo "  test            Build and run the CTest suite (requires Python 3)"
	@echo "  run             Build and run locally (set ARGS=\"./path\")"
	@echo "  install         Install to PREFIX/bin (default: /usr/local/bin)"
	@echo "  clean           Remove the CMake build directory"
	@echo "  help            Show this message"
	@echo
	@echo "Vars: CMAKE, BUILD_DIR, CMAKE_BUILD_TYPE, PREFIX, ARGS"
