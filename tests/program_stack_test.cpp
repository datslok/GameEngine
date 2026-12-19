#include <cassert>
#include <cstddef>
#include <thread>

#define WIN32_LEAN_AND_MEAN
#include <windows.h>

namespace {
    // How much memory Windows set aside for the calling thread's stack.
    std::size_t stackBytes() {
        ULONG_PTR low = 0;
        ULONG_PTR high = 0;
        GetCurrentThreadStackLimits(&low, &high);
        return high - low;
    }
}

// Every thread gets the stack CMakeLists.txt asks the linker for, whichever linker it is: lld's own choice is half of it,
// and a deep recursion would end the game. The game and both test programs are linked with the same options.
void testProgramStack() {
    constexpr std::size_t expected = 2 * 1024 * 1024;
    assert(stackBytes() == expected);

    // A thread started without a size, as the job system's are, takes the program's.
    std::size_t threadBytes = 0;
    std::thread([&] { threadBytes = stackBytes(); }).join();
    assert(threadBytes == expected);
}
