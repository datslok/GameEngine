# Short names for building and running Mewton: make, make run GAME=forest, make test-release. CMake and Ninja do the
# building: the sources, flags and shaders are in CMakeLists.txt (docs/architecture/build.md).

SHELL := /bin/sh
.SHELLFLAGS := -c

# Ninja builds on every core; two of them at once would write the same files.
.NOTPARALLEL:

# debug (the default) or release; make release and the other -release names set it.
BUILD ?= debug
ifeq ($(BUILD),release)
    PROGRAMS := build/release
else ifeq ($(BUILD),debug)
    PROGRAMS := build
else
    $(error BUILD must be debug or release, not $(BUILD))
endif

# JOBS=1 builds a file at a time; empty, on every core.
JOBS ?=
BUILD_TARGETS := cmake --build --preset $(BUILD) $(if $(JOBS),--parallel $(JOBS)) --target

# GAME picks the game for run and the golden targets (the names are in src/app/game_registry.cpp). Empty: run starts the
# light lab, the golden targets cover every game. Variables given on the command line reach the -release names too.
GAME ?=
GAME_OPTION := $(if $(GAME),--game $(GAME))

# The renderer's Vulkan validation layers (debug builds): MSYS2 installs them beside its DLLs, where the Vulkan loader
# does not look on its own, so every program make runs is told the folder.
export VK_ADD_LAYER_PATH ?= $(shell cygpath -w /ucrt64/bin 2>/dev/null)

# CMake's first run writes this; later it runs again by itself when a CMake file changes, but not for the presets.
CONFIGURED := build/cmake/build.ninja

RELEASE_NAMES := run-release test-release test-slow-release test-parked-release gputest-release

.PHONY: all release run tests test test-slow test-parked gputest golden golden-save shaders clean \
        yardstick yardstick-quick yardstick-dress $(RELEASE_NAMES)

all: $(CONFIGURED)
	$(BUILD_TARGETS) game

$(CONFIGURED): CMakePresets.json
	cmake --preset mewton
	@touch $@

shaders: $(CONFIGURED)
	$(BUILD_TARGETS) shaders

run: all
	./$(PROGRAMS)/game.exe $(GAME_OPTION)

# The test program alone, not run (tools/visible_tests.ps1 runs it in a window).
tests: $(CONFIGURED)
	$(BUILD_TARGETS) tests

# Side by side.
test: tests
	python -I -B tools/cpp_tests.py $(PROGRAMS)/tests.exe

# The slow tests (tests/test_main.cpp, slowTests): vertex block descent and its coarse levels, left out of make test.
test-slow: tests
	./$(PROGRAMS)/tests.exe --slow

# The tests of work on hold (tests/test_main.cpp, parkedTests): the light probes and the cloth, left out of make test.
test-parked: tests
	./$(PROGRAMS)/tests.exe --parked

# Golden images (src/engine/golden.h): golden-save renders every game's fixed views as the references in
# tests/golden/<GPU>/<game>/, golden compares fresh captures with them (captures and difference heatmaps go to
# build/golden/<GPU>/<game>/). They need a GPU.
golden: all
	./$(PROGRAMS)/game.exe --golden-check $(GAME_OPTION)

golden-save: all
	./$(PROGRAMS)/game.exe --golden-save $(GAME_OPTION)

# The GPU test tier (tests/gpu): every shader library's functions run in compute shaders on fixed inputs and compared
# with their C++ mirrors, then the golden images. Needs a GPU, so it is not part of make test.
gputest: $(CONFIGURED)
	$(BUILD_TARGETS) game gputests
	./$(PROGRAMS)/gputests.exe
	./$(PROGRAMS)/game.exe --golden-check

# The same names on the release build. Running the tests optimised as well catches bugs that only show at -O2
# (uninitialised variables, code that breaks the language rules the optimiser relies on).
release:
	$(MAKE) BUILD=release all

$(RELEASE_NAMES): %-release:
	$(MAKE) BUILD=release $*

# The cloth yardstick (app/cloth_yardstick_run.h) on the release build, whose times are the ones to compare. The quick
# form, for development (a minute): the CPU rows only, at the fabric's substeps, on fewer sheets settled less. The
# dress form: the full run's last table alone, the dress on the mannequin at four spacings, CPU and GPU.
yardstick yardstick-quick yardstick-dress: release
	./build/release/game.exe --cloth-$@

clean:
	rm -rf build/cmake build/release build/game.exe build/tests.exe build/gputests.exe build/*.dll assets/shaders/*.spv tests/gpu/shaders/*.spv
