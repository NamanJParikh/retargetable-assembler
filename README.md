# Retargetable Assembly

[![Tests](https://github.com/NamanJParikh/retargetable-assembler/actions/workflows/tests.yml/badge.svg)](https://github.com/NamanJParikh/retargetable-assembler/actions/workflows/tests.yml)

SimpleASM is a small educational compiler for a register-based assembly-like
language. It parses one program into a shared intermediate representation, then
emits a runnable Python emulator or native Linux executables for x86-64 and
AArch64. The project is intended to explore compiler backends, machine
instructions, executable formats, and testing techniques.

## Features

- A compact but powerful language with `.DATA` and `.CODE` sections, 16 64-bit general
  registers (`R0`-`R15`), a persistent condition register (`Rc`), and
  arithmetic, memory, branching, and text-output instructions.
- One parser and program representation shared by independent emitters.
- Native x86-64 and AArch64 Linux ELF64 output, generated directly by the
  compiler without invoking an assembler or linker.
- A Python emitter that produces a readable, runnable emulator and reports the
  final guest registers and storage.
- Conservative compile-time rejection of statically provable out-of-bounds
  memory/text accesses and division by a known zero divisor, plus runtime
  bounds checks that stop a program before any access outside its storage.

The supported emitters are `python`, `x86`, and `arm`.

## Build

From the repository root, build the C++17 compiler with `clang++`, `g++`, or
another C++17 compiler:

```sh
c++ -std=c++17 -O2 SimpleASM/compiler.cpp -o SimpleASM/compile
```

## Quick start

Create a small program:

```sh
cat > /tmp/hello.sasm <<'EOF'
.DATA
MESSAGE t'Hello from SimpleASM!'
.CODE
START LI R0, d0
      WRTE MESSAGE
      EXIT
EOF
```

Use the Python emitter to generate and run an emulator:

```sh
./SimpleASM/compile --emit python /tmp/hello.sasm
python3 /tmp/hello.py
```

The generated Python script writes the program's text to standard output, then
prints its final register and storage state. The process status is the low byte
of `R0`.

To inspect the parsed program without generating a target:

```sh
./SimpleASM/compile --emit print /tmp/hello.sasm
```

This is also the default when `--emit` is omitted: the compiler prints the
parsed program.

## Emitters and output

```sh
# Python source: writes /tmp/hello.py by default
./SimpleASM/compile --emit python /tmp/hello.sasm

# Native x86-64 Linux ELF: writes /tmp/hello-x86.out
./SimpleASM/compile --emit x86 -o /tmp/hello-x86.out /tmp/hello.sasm

# Native AArch64 Linux ELF: writes /tmp/hello-arm.out
./SimpleASM/compile --emit arm -o /tmp/hello-arm.out /tmp/hello.sasm
```

Python, x86, and ARM output paths can also be selected with `-o` or `--output`.
Without an explicit output path, the compiler writes Python files with a `.py`
extension and native executables with a `.out` extension beside the source
file. The native targets are Linux executables: run x86 output on x86-64 Linux
and ARM output on AArch64 Linux. On other hosts, a suitably configured Linux
container or emulator can be used. For example, with Docker:

```sh
docker run --rm --platform linux/arm64 \
  --volume /tmp:/work --workdir /work ubuntu:24.04 ./hello-arm.out
```

Use `--help` for the command-line options. The `--x86-state-fd <fd>` and
`--arm-state-fd <fd>` options enable optional final-state snapshots on an
inherited file descriptor for debugging; both use the same binary snapshot
format.

## Design highlights

### Retargetable front end

The parser converts source into a `Program` containing ordered data entries,
instructions, operands, and a symbol table. Emitters consume that shared
representation through a common interface, keeping parsing and language
semantics separate from target instruction encoding. This makes it possible
to compare different backends on the same input without changing the source
program.

### Register spilling

The guest language exposes 16 general registers, more than either backend can
dedicate safely to guest values while also reserving native registers for
address calculations, arithmetic, and Linux system calls.

- The x86-64 emitter maps guest `R0`-`R8` directly to native registers and
  stores `R9`-`R15` in zero-initialized eight-byte slots in the writable data
  segment.
- The AArch64 emitter maps `R0`-`R9` to `X19`-`X28`, which survive Linux system
  calls, and spills `R10`-`R15` to six eight-byte slots after declared program
  storage.

Spilled values are loaded into scratch registers when needed and written back
when modified. The condition register is stored separately so comparisons
remain observable by later conditional branches. Internal spill and condition
slots are excluded from guest storage snapshots.

### Python as a differential reference

The Python emitter implements the same 64-bit register and memory model in
generated, inspectable Python code. The emitter test suite runs SimpleASM
fixtures through Python, x86, and ARM and checks each one directly against the
fixture's expected JSON: exit status, standard output and error, every
register the program defines, the condition register, and the complete
storage. Native runs read these from the executable's final-state snapshot
(`--x86-state-fd` / `--arm-state-fd`). A register holding a data address is
written as `data+N`, which Python holds as `N` and the native targets as the
data segment's address plus `N`. The expected JSON is itself checked against
`spec_reference.py`, a small interpreter written only from the SPEC, which
also drives seeded random-program tests. This provides a portable reference
for validating native backends, including register spilling and memory
behavior.

## Tests

Run the parser and emitter suites from the repository root:

```sh
python3 SimpleASM/test-scripts/test_parser.py
python3 SimpleASM/test-scripts/test_emitters.py
```

The emitter suite uses Docker to run the native Linux executables (`linux/amd64`
for x86 and `linux/arm64` for ARM); Docker is not required for the parser
suite or for the Python emitter's runtime tests. If Docker is missing, or cannot start containers for one platform, the
affected native runtime tests are skipped and listed at the end of the run
rather than failing, so check that summary before treating a run as complete.

### Running the ARM tests

The ARM runtime tests always run the generated executable in a `linux/arm64`
Docker container, so the host needs Docker that can start arm64 containers:

- **arm64 hosts (Apple Silicon Macs, AArch64 Linux):** arm64 containers run
  natively. Install Docker Desktop on macOS, or Docker Engine on Linux, make
  sure the daemon is running, then run the suite as above. On the same host,
  x86 tests run through Docker's amd64 emulation (Rosetta or QEMU), which is
  slower but works.
- **x86-64 Linux hosts:** register QEMU user-mode emulation for arm64 first,
  for example with `docker run --privileged --rm tonistiigi/binfmt --install arm64`
  (or your distribution's `qemu-user-static` and `binfmt-support` packages).
  Docker Desktop on Intel Macs and Windows already includes this.

Check that arm64 containers work before running the suite:

```sh
docker run --rm --platform linux/arm64 ubuntu:24.04 uname -m   # prints aarch64
```

On an AArch64 Linux host you can also run a generated ARM executable directly,
without Docker, for example `./hello-arm.out`, but the test suite itself still
uses Docker.

### Continuous integration

The [Tests workflow](.github/workflows/tests.yml) runs both suites on every push
to `main` and on every pull request. It builds the compiler with both `clang++`
and `g++`, registers QEMU so the x86-64 GitHub runner can also start `linux/arm64`
containers, and fails if any native runtime test is skipped, so a green run means
the Python, x86, and ARM backends were all exercised.

More details about fixtures, snapshots, and test behavior are in
[`SimpleASM/test-scripts/README.md`](SimpleASM/test-scripts/README.md).

## Repository note

The `kaleidoscope/` directory contains the separate LLVM Kaleidoscope tutorial
compiler. This project began as an exploration into LLVM and compilers and evolved into SimpleASM.

## License

This project is licensed under the [MIT License](LICENSE).

The code in `kaleidoscope/` is adapted from the
[LLVM Kaleidoscope tutorial](https://llvm.org/docs/tutorial/MyFirstLanguageFrontend/index.html),
which is part of the LLVM Project and licensed under the
[Apache License v2.0 with LLVM Exceptions](https://llvm.org/LICENSE.txt).
Portions derived from the tutorial remain under that license.

# Personal Notes (taken throughout the project)

## Intro

So I decided to make some compilers. This is primarily an educational project for 
me, so the goal is to cover a lot of breadth and make working programs, not
necessarily of the best quality or optimization. I have a few more specific goals.

1. Get back into C++. 
    - I haven't touched C++ in a long time. Though I used C regularly through 
    college, I never needed C++ except for a small Arduino project.
2. Practice applying theory throughout implementation.
    - I love learning theory and I love building things. On paper, we want to
    extrapolate good design principles from theory and then build according to 
    those. In both school and work, I don't always get the chance to fully reason
    through the best design myself because things need to get done and good 
    principles are already agreed upon.
3. AI, of course
    - My job is one of the more cautious with AI usage, and the platforms we work
    on don't make using AI easy. I want to make more use of coding agents, but
    still maintain caution and verification at every step.
    - So much I see today is demos and prototypes that are great for funding 
    rounds because AI builds for appearances. But they don't always function great
    as full products. I'd like to make my own impression of best practices for
    coding with AI, not too crazed but also not too hesitant.
4. Open source exposure
    - I've always liked the idea of open source development and hope to contribute
    to projects like LLVM one day.
5. Going lower level
    - I'm very interested in working more with instruction sets, programming
    optimization, and thinking about how code actually runs on hardware. In
    this project, I plan to dig into the LLVM optimization passes and backend to
    learn more about connecting high-level computing tasks to optimized instructions.

## Part 1: The LLVM Tutorial

The LLVM tutorial creates a compiler for the toy language Kaleidoscope, and my
following of it can be found in ```./kaleidoscope```. Since this is a tutorial
with reference code, I won't use AI for this section.

### Chapters 1, 2, 3
Largely followed the tutorial but skipping extern. Tbh because I just don't care 
about it.

### Chapter 4
Decided to skip optimizatons and JIT in favor of completing the language syntax.
I will return after the later chapters on building your own JIT. 

### Chapter 5
Implemented the lexer, AST, and parser portions without the tutorial.

### Chapters 6, 7
Continued following the tutorial and implementing parts that were familiar (such
as lexer and AST extensions) independently before looking at the reference code.

### Chapter 8
Followed the tutorial, tested a few different functions using the variety of
syntax implemented.

## Part 2: Simple Assembly

To work more with machine code, I'll make a fairly simple but functional assembly
language and assemble it to a few architectures, as well as just a simple Python
emulator.

The main complexity here is in providing more registers than are available to 
use freely in machine architectures. This requires emitting machine code that 
manually manages some registers using memory rather than directly mapping to 
hardware registers.

To be honest, I'm not sure there's any value to this assembly language beyond
being educational. The point of writing code in assembly is to take full advantage
of the specific hardware details, so abstracting away the specific architecture 
makes it a futile exercise. But there's a lot to learn here and I'm not too 
concerned at this stage about the scheduling and allocation problems of a full 
IR backend.

### Parsing

The parser is quite straightforward because of how simple the language is. I
started using Copilot and Claude to help speed along the more tedious 
implementation like having to handle each individual instruction and also to 
quickly write entry points for testing.

### Python emulator

The purpose of this is mostly just to work through the process of an emitter
while producing an easily readable and runnable result. 

### x86 Emitter

This is the first really significant chunk of this part. I got some good experience
working out design decisions and details as part of the process of implementing
it with AI and forcing it to go step by step and verify each step. There's a lot
of debugging and verification that still had to be done, but it certainly made
the process a lot faster. I found a good balance of the size of each step so that
I've moved through it quickly but the chunks of AI generated code are still a 
reviewable and editable size. This made verifying the code and debugging the bugs 
I did find a pleasant process.

I also had to relearn a bunch about x86 and learn more about executable formats
and how to format machine code instructions and emit them. The LLVM backend code
was very useful to review for getting comfortable with the idea of producing
a raw executable and understanding how to handle issues like instruction encoding
and addressing.

### Code Review AI-generated code

I'm finding the generated code even by the currently lowest-tier models to be
quite good, although not the most polished. It definitely continues to need good
review to keep good design and consistent structure throughout the program. It's also 
just good practice to reign in the models a bit because they get a bit overzealous
with making changes, and I don't want the code to get away from me too much.

### Unit Testing

This is definitely made a lot more efficient with AI, but I'm finding that it 
needs some pointers to get comprehensive tests. Unrelated to AI, I've never
used elaborate testing tools like the python unittest library, so I'm finding
the process very informative.

### Differential Testing and Resolving Issues

I've focused a lot of effort into the testing methodology, ensuring it's simple to use,
comprehensive, and fairly rigorous. There are certainly more rigorous methods I 
could use, but I think differential testing is sufficient for the sake of
this project. In particular, using the LLVM backend as reference and comparing 
program byte by byte or at least the state line by line would be more thorough, 
something I may come back to after implementation is done. 

I think testing is perhaps the best place to start when using AI-generated code
since it makes it so easy for agents to catch bugs as they go. It would also 
ensure tests are generated based on the SPEC and not the existing implementation
if the implementation doesn't exist yet. Because I learned this, I've prioritized
building and polishing the testing before moving on to implement the ARM emitter.
I think this will make that process much smoother and leave me with more confidence
in the final code.

I'm finding that the AI tools still tend to take shortcuts, like making tests
based on the compiler behavior rather than calculating expected behavior from the
SPEC, but with interruption and correction, they get there in the end. 

It is encouraging to see that asking AI to review the code and list issues it finds
produces a lot of the same issues I found in code review and was concerned about 
when testing, such as dead code and insufficient error parsing around `stoi` and
`stoll`.

### Final Polishes

I decided to put Claude to work on pulling everything together: making all the testing
airtight, resolving final bugs, cleaning up documentation, etc. The process went
very quickly with me basically dumping the to-do list from my notes in and spinning
up threads for each one. The productivity opened up a lot of doors for things I 
previously wasn't prioritizing for the sake of time, like making a reference emulator
based on the SPEC and adding CI on GitHub. 

The main area where I had to give extra input / direction was for the documentation. 
I wanted to make sure all the important designs were documented and often had to
explicitly prompt to add a SPEC or README update to a PR. Nevertheless, it was definitely
a lot easier to review the changes and get through a pile of PRs for bug fixes and 
polishes because of the limited scope, making AI a great tool for this part in my opinion.
