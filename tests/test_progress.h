#pragma once

#include <cstddef>
#include <iosfwd>
#include <string>
#include <vector>

/*
* Says which test runs: a message the progress window reads (docs/architecture/progress-window.md) when the program was
* started through tools/run.py, else a counted line, "[12/230] testVec3". Either way a failing test's name stands just
* above its message. The weighing by last run's times is the window's.
*/
class TestProgress {
public:
    // names: every test to come, in order.
    TestProgress(std::ostream& out, std::vector<std::string> names, bool toStarter);

    // The test at this index starts.
    void start(std::size_t index) const;

private:
    std::ostream& out;
    std::vector<std::string> names;
    bool toStarter;
};

// Whether tools/run.py started this program, which sets PROGRESS_LINES.
bool startedByStarter();
