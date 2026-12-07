# SimpleASM test scripts

### Parser

Run the parser regression suite from the repository root:

```sh
python3 SimpleASM/test-scripts/test_parser.py
```

The parser harness runs the compiler with `--emit print` and compares its
parsed-program output to the paired `parser/*.expected.txt` snapshots. Its
fixtures cover every opcode, operand type, immediate type, addressing form,
label handling, data-only and code-only programs, and empty input. It also
checks malformed numeric values, text commas, exact register and label syntax,
unknown labels, invalid operand counts and types, out-of-range immediates,
duplicate code and `DEF` labels, and malformed addresses and text.

### Emitters

Build `SimpleASM/compile`, then run the combined Python/x86/ARM differential
suite from the repository root:

```sh
python3 SimpleASM/test-scripts/test_emitters.py
```

The harness reads its fixture corpus from `emitter-tests/shared/` and
`emitter-tests/additional/`. Each runtime fixture has an `.expected.json`
holding the final state the SPEC requires: exit status, standard output and
error, registers R0-R15, `Rc`, and the complete program storage. A register
that holds a data address is written as `"data+N"` (byte N of storage); the
Python emulator must hold N and the native targets the writable segment's
virtual address plus N. The SPEC leaves initial register values undefined, so
a register, `rc`, or `exit_status` that the program never sets is left out of
the file and not checked, even though the emitters happen to zero registers.
Every emitter is checked against the expectations
directly, not only against another emitter, so a bug shared by two emitters
still fails.

The expectations are themselves verified by `spec_reference.py`, a small
SimpleASM interpreter written from `SimpleASM/SPEC.md` that shares no code with
the compiler. It refuses programs whose result the SPEC leaves undefined
(reading a register before writing it, runtime division by zero, or
arithmetic on data addresses), so no fixture can depend on unspecified
behavior. A runtime out-of-bounds access raises `OutOfBounds`, which records
the output written before the program stopped with status 1. To write the
expected results for a new fixture, run
`python3 SimpleASM/test-scripts/spec_reference.py path/to/fixture.sasm` and
review the output before saving it as `fixture.expected.json`.

The `additional/program_*.sasm` fixtures are longer programs (number
formatting, sorting and searching, a sieve, a small stack VM, register
pressure, bit hashing, and signed arithmetic) that exercise many instructions
together. They follow the same rules as the other fixtures.

The suite also generates random, always-terminating programs that write
every register first (biased towards
the spilled registers R9-R15) and compares every emitter with
`spec_reference.py`. Set `SIMPLEASM_FUZZ_SEED` and `SIMPLEASM_FUZZ_COUNT` to
change the seed (default 1) and number of programs (default 150); a failure
prints the program and its seed.

Compiler checks cover default output paths, state-snapshot options, statically
invalid accesses and division by zero, invalid memory widths and shift
amounts, invalid condition codes, and register restrictions, including `Rc`
used as a general register or address base on every target.

The runtime bounds tests run loads, stores, and `WRTE` just past either end of
storage, and accesses right at its edges, on all three targets, and check
them against `spec_reference.py` too. As the SPEC's "Memory Bounds" section
requires, an out-of-bounds access must stop the program with status 1. An
in-bounds access at the edge must also leave the spilled registers R9-R15 and
`Rc` untouched, which checks the compiler's layout (see "Runtime Bounds
Checks" in the SPEC's technical sections).

Python runtime tests always run. Docker is required to execute generated ELF
files; x86 tests use `linux/amd64` and ARM tests use `linux/arm64`, and each
target runs all its programs in a single container. When Docker, or one of
those platforms, is unavailable, the affected runtime tests are skipped and
listed in a summary at the end of the run.

To run the ARM tests, Docker must be able to start `linux/arm64` containers. On
an arm64 host (Apple Silicon, AArch64 Linux) they run natively. On x86-64
Linux, register QEMU emulation first, for example with
`docker run --privileged --rm tonistiigi/binfmt --install arm64`. Confirm with
`docker run --rm --platform linux/arm64 ubuntu:24.04 uname -m`, which should
print `aarch64`. See the top-level README for more detail.

For x86-64 ELF tests on macOS, run the generated executable in an `amd64` Linux
container. `--x86-state-fd 3` enables a final-state snapshot on inherited file
descriptor 3, separate from program stdout:

```sh
SimpleASM/compile --emit x86 --x86-state-fd 3 -o /tmp/program.out path/to/program.sasm
docker run --rm --platform linux/amd64 -v /tmp:/work -w /work ubuntu:24.04 \
  sh -c 'exec 3>state.bin; exec ./program.out'
```

The snapshot file is `/tmp/state.bin` on the host. Its binary layout is
documented in `SimpleASM/SPEC.md`; it contains the x86 backend's supported
registers R0-R15, Rc, and the final program storage bytes.
Display it from the repository root with:

```sh
python3 SimpleASM/test-scripts/show_emitter_state.py /tmp/state.bin
```

The script prints registers in decimal and hexadecimal and storage in
offsetted hexadecimal/ASCII rows. If no path is provided, it reads `state.bin`
from the current directory.

The ARM emitter supports the same snapshot format using
`--arm-state-fd <fd>`. It writes an executable beside the source with a `.out`
extension by default; `-o` can select another path.

```sh
SimpleASM/compile --emit arm --arm-state-fd 3 -o /tmp/program.arm path/to/program.sasm
docker run --rm --platform linux/arm64 -v /tmp:/work -w /work ubuntu:24.04 \
  sh -c 'exec 3>state-arm.bin; exec ./program.arm'
python3 SimpleASM/test-scripts/show_emitter_state.py /tmp/state-arm.bin
```

The ARM snapshot includes R0-R15, Rc, and declared program storage, excluding
its internal spill slots and condition-state storage.
