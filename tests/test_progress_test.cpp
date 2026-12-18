#include "test_progress.h"

#include <cassert>
#include <sstream>
#include <string>
#include <vector>

namespace {
    const std::vector<std::string> names{"testA", "testB"};

    // Run through tools/run.py: every test's name first, so the window can weigh each by its last time, then each start.
    void testTheStarterIsTold() {
        std::ostringstream out;
        const TestProgress progress{out, names, true};
        assert(out.str() == "##progress {\"steps\": [\"testA\", \"testB\"]}\n");

        out.str("");
        progress.start(1);
        assert(out.str() == "##progress {\"start\": \"testB\"}\n");
    }

    // Run by hand: a counted line as each test starts, as Ninja's, and nothing before the first.
    void testATerminalGetsCountedLines() {
        std::ostringstream out;
        const TestProgress progress{out, names, false};
        assert(out.str().empty());

        progress.start(0);
        progress.start(1);
        assert(out.str() == "[1/2] testA\n[2/2] testB\n");
    }
}

void testTestProgress() {
    testTheStarterIsTold();
    testATerminalGetsCountedLines();
}
