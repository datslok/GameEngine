# Building

How the source becomes a program: compiling and linking, what decides which files are built again, why there are two builds, and what each tool in the chain is for. The exact commands, flags and folders are in [the build reference](../architecture/build.md).

## Two steps: compile, then link

A C++ program is built in two steps.

- **Compiling** turns one `.cpp` file into an **object file**: machine code with holes in it. A call to a function defined elsewhere is left as a name to be filled in.
- **Linking** takes every object file and the libraries, gives each function its place, and fills the holes. The result is `game.exe`.

An `#include` is nothing clever: the compiler pastes the header's text in. So the compiler sees each `.cpp` as one long text, headers and all, and knows nothing of the other `.cpp` files. That has two consequences.

- **Files compile independently,** so a build uses every core at once.
- **A change to a header reaches every file that includes it,** directly or through another header. Changing a `.cpp` rebuilds one object. Changing `math/vec3.h`, which nearly everything includes, rebuilds hundreds.

This is why a header includes only what it needs, and why the bodies of functions live in `.cpp` files. Tiny maths is the exception: a function can be **inlined** (its code copied into the caller, saving the call) only where the compiler can see its body, so `Vec3`'s operators are written in the header, and the rebuilds are the price.

## What has to be built again

Think of the build as a graph. Each file is a node, and an arrow runs from each input to what is made from it: source and headers to an object, objects to the program. After an edit, only what lies downstream of the edited file is out of date. The time to rebuild then grows with what you changed, not with the size of the engine.

Getting this right takes more than comparing the files' times:

- **Headers are found by the compiler,** which writes a list of every file it read while compiling. Nobody keeps that list by hand, so it cannot be wrong.
- **The command counts as an input too.** If a file's flags change, its old object is as stale as if its text had changed, though no file is newer. Ninja keeps each command and compares it.

## Three tools, three jobs

| Tool | Its job |
|---|---|
| CMake | Reads `CMakeLists.txt`, which says what the programs are and how they are compiled, and writes the graph out |
| Ninja | Walks the graph: finds what is stale, and runs the commands side by side in an order that respects the arrows |
| make | Short names to type, such as `make release`; it only calls CMake |

The split looks like one tool too many, but each half is simpler for it. CMake is asked rarely and can afford to think. Ninja runs at every build and is made to do almost nothing: a build with nothing to do ends at once. Editors read the same description, so they know every file's flags.

## Two builds

The engine is built two ways, because the best program to inspect and the best one to run are different.

- **Debug** (`-O0`) translates the source line by line. A debugger can stop anywhere and show every variable, at the price of speed.
- **Release** (`-O2`) lets the compiler rearrange, inline and drop code, as long as the result is the same. The physics runs about seven times faster.

"The same" holds only for a correct program. One that reads an uninitialised variable, say, has no defined meaning, and the two builds may disagree about it. So both are built while working on something: each shows warnings and bugs the other hides.

Two common speed flags are banned.

- `-DNDEBUG` removes every `assert`, which is how the tests check anything at all.
- `-ffast-math` lets the compiler treat floating-point numbers as real numbers. They are not: (a + b) + c and a + (b + c) round differently, so reordering changes the last bits. The simulation promises the same bits every run ([testing.md](testing.md)), and checks for NaN would quietly stop working.

## Why the linker matters

Compiling is shared between cores and skips what hasn't changed. Linking does neither very well: at any change the whole program is put together again. For a one-line edit, the usual case, it can be a large part of the wait.

This is **Amdahl's law**. If a share s of the work cannot be spread out, n cores speed the whole up by at most

  1 / (s + (1 − s) / n),

which never passes 1 / s, however many cores there are. Past a point, more cores stop helping, and only the part that cannot be spread out is worth making faster. The engine is linked by `lld`, LLVM's linker, which does the same job as GCC's usual one several times as fast.

Linkers differ in small defaults too. `lld` sets aside half the stack GCC's does, so the size is now written down rather than inherited, and a test reads what a running program really got.

## One description for everyone

A build is only worth trusting if the same source gives the same program for everyone.

- **A missing tool stops the build** instead of being replaced by another one, since a different linker makes a different program.
- **Every text file ends its lines the same way** (LF) on every PC, set in `.gitattributes` rather than left to each PC's git.
- **Shaders are part of the graph.** They are compiled to SPIR-V by the same build, and a shader is rebuilt when a header it shares with C++ changes, so the two sides never disagree about a number.
