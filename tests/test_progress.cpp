#include "test_progress.h"

#include <cstdlib>
#include <ostream>
#include <utility>

// The starter needs every name before the first test runs: the bar's whole is the sum of their times last run.
TestProgress::TestProgress(std::ostream& out, std::vector<std::string> names, bool toStarter)
    : out(out), names(std::move(names)), toStarter(toStarter) {
    if (!toStarter) {
        return;
    }

    out << "##progress {\"steps\": [";
    const char* separator = "";

    for (const std::string& name : this->names) {
        out << separator << '"' << name << '"';
        separator = ", ";
    }

    out << "]}" << std::endl;
}

// Flushed, as a failing assert ends the program without writing out what is held back.
void TestProgress::start(std::size_t index) const {
    if (toStarter) {
        out << "##progress {\"start\": \"" << names[index] << "\"}" << std::endl;
    } else {
        out << "[" << index + 1 << "/" << names.size() << "] " << names[index] << std::endl;
    }
}

bool startedByStarter() {
    return std::getenv("PROGRESS_LINES") != nullptr;
}
