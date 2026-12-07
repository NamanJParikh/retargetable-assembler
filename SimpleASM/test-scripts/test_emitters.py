"""Test the Python, x86, and ARM SimpleASM emitters against the SPEC.

Every runtime fixture has an ``.expected.json`` file describing the final
state required by SimpleASM/SPEC.md. Those expectations are themselves checked
against ``spec_reference.py``, an interpreter written from the SPEC that shares
no code with the compiler. Each emitter's output is then compared with the
expectations directly, so a bug shared by two emitters cannot hide behind a
differential comparison between them.

Register values in ``.expected.json`` are integers, or ``"data+N"`` for a
register that holds the address of byte N of program storage. The SPEC does
not define initial register values, so a register (or ``rc``, or
``exit_status``) that the program never sets is left out and not checked. The Python
emulator represents that address as N; the native emitters represent it as the
writable segment's virtual address plus N.

Python runtime tests always run. Native runtime tests need Docker: x86 uses a
``linux/amd64`` container and ARM a ``linux/arm64`` container. Each native
target runs all of its programs in a single container to keep the suite fast.

Environment variables:
  SIMPLEASM_FUZZ_SEED    seed for the random-program tests (default 1)
  SIMPLEASM_FUZZ_COUNT   number of random programs (default 150)
"""
import json
import os
from pathlib import Path
import random
import re
import shutil
import struct
import subprocess
import sys
import tempfile
import unittest

from show_emitter_state import read_snapshot
import spec_reference


SCRIPT_DIR = Path(__file__).resolve().parent
EMITTER_FIXTURE_DIR = SCRIPT_DIR / "emitter-tests"
SHARED_FIXTURE_DIR = EMITTER_FIXTURE_DIR / "shared"
ADDITIONAL_FIXTURE_DIR = EMITTER_FIXTURE_DIR / "additional"
COMPILER = SCRIPT_DIR.parent / "compile"
DOCKER_IMAGE = "ubuntu:24.04"
FIXTURE_SOURCES = sorted(SHARED_FIXTURE_DIR.glob("*.sasm")) + sorted(
    ADDITIONAL_FIXTURE_DIR.glob("*.sasm")
)
FUZZ_SEED = int(os.environ.get("SIMPLEASM_FUZZ_SEED", "1"))
FUZZ_COUNT = int(os.environ.get("SIMPLEASM_FUZZ_COUNT", "150"))

NATIVE_TARGETS = {
    "x86": {
        "platform": "linux/amd64",
        "state_flag": "--x86-state-fd",
        "elf_machine": 0x3E,
        "diagnostic_name": "x86",
    },
    "arm": {
        "platform": "linux/arm64",
        "state_flag": "--arm-state-fd",
        "elf_machine": 183,
        "diagnostic_name": "ARM",
    },
}
DIAGNOSTIC_NAMES = {"python": "Python", "x86": "x86", "arm": "ARM"}


# ---------------------------------------------------------------------------
# Helpers
# ---------------------------------------------------------------------------

def fixture_label(source):
    return source.relative_to(EMITTER_FIXTURE_DIR).as_posix()


def load_expected(source):
    return json.loads(source.with_suffix(".expected.json").read_text())


def runtime_fixtures():
    return [source for source in FIXTURE_SOURCES if not load_expected(source).get("compile_error")]


def compile_program(target, source, output=None, state_snapshot=False):
    command = [str(COMPILER), "--emit", target]
    if state_snapshot:
        command.extend([NATIVE_TARGETS[target]["state_flag"], "3"])
    if output is not None:
        command.extend(["-o", str(output)])
    command.append(str(source))
    return subprocess.run(
        command, capture_output=True, text=True, timeout=15, check=False
    )


def python_env():
    env = os.environ.copy()
    env["PYTHONDONTWRITEBYTECODE"] = "1"
    return env


def run_python(script):
    return subprocess.run(
        [sys.executable, str(script)],
        capture_output=True,
        text=True,
        timeout=20,
        check=False,
        env=python_env(),
    )


def read_python_state(stdout):
    """Split generated-Python output into (program stdout, R0, registers, Rc, storage)."""
    marker = "\nReturn code (R0): "
    program_stdout, separator, state = stdout.rpartition(marker)
    if not separator:
        raise AssertionError("Python emitter did not print its final-state report")

    return_code, _, state = state.partition("\n")
    registers = {
        f"R{index}": int(value)
        for index, value in re.findall(r"^  R(\d+): (\d+)$", state, re.MULTILINE)
    }
    rc_match = re.search(r"^  Rc: (\d+)$", state, re.MULTILINE)
    storage_match = re.search(
        r"^Storage contents \(hex\): ([0-9a-f]*)$", state, re.MULTILINE
    )
    if len(registers) != 16 or not rc_match or not storage_match:
        raise AssertionError("Python emitter final-state report is malformed")
    return (
        program_stdout,
        int(return_code),
        registers,
        int(rc_match.group(1)),
        bytes.fromhex(storage_match.group(1)),
    )


def read_writable_segment(path, machine=0x3E):
    """Return (virtual address, memory size) of an ELF64's writable PT_LOAD."""
    image = path.read_bytes()
    if image[:4] != b"\x7fELF" or image[4] != 2 or image[5] != 1:
        raise AssertionError(f"{path.name} is not a little-endian ELF64 executable")
    if struct.unpack_from("<H", image, 18)[0] != machine:
        raise AssertionError(f"{path.name} does not target ELF machine {machine:#x}")

    program_header_offset = struct.unpack_from("<Q", image, 32)[0]
    program_header_size = struct.unpack_from("<H", image, 54)[0]
    program_header_count = struct.unpack_from("<H", image, 56)[0]
    for index in range(program_header_count):
        header_offset = program_header_offset + index * program_header_size
        kind, flags, _, virtual_address, _, _, memory_size, _ = struct.unpack_from(
            "<IIQQQQQQ", image, header_offset
        )
        if kind == 1 and flags & 2:
            return virtual_address, memory_size
    raise AssertionError(f"{path.name} has no writable load segment")


def expected_register(expected, name, data_base):
    """Resolve an expected register value for an emitter whose storage starts at data_base."""
    value = expected["registers"][name]
    if isinstance(value, str):
        match = re.fullmatch(r"data\+(-?\d+)", value)
        if not match:
            raise AssertionError(f"Malformed expected register value {name}={value!r}")
        return (data_base + int(match.group(1))) & spec_reference.MASK64
    return value


def docker_unavailable_reason(platform=None):
    if shutil.which("docker") is None:
        return "Docker is required to run native executable tests"
    try:
        docker_info = subprocess.run(
            ["docker", "info"], capture_output=True, text=True, timeout=15, check=False
        )
    except subprocess.TimeoutExpired:
        return "Docker is unavailable: `docker info` timed out after 15 seconds"
    except OSError as error:
        return f"Docker is unavailable: could not run `docker info`: {error}"
    if docker_info.returncode != 0:
        detail = docker_info.stderr.strip()
        suffix = f": {detail}" if detail else ""
        return f"Docker is unavailable or its daemon is not running{suffix}"

    if platform:
        try:
            platform_check = subprocess.run(
                ["docker", "run", "--rm", "--platform", platform, DOCKER_IMAGE, "true"],
                capture_output=True,
                text=True,
                timeout=60,
                check=False,
            )
        except subprocess.TimeoutExpired:
            return f"Docker could not start a {platform} container within 60 seconds"
        except OSError as error:
            return f"Docker could not run a {platform} container: {error}"
        if platform_check.returncode != 0:
            detail = platform_check.stderr.strip()
            suffix = f": {detail}" if detail else ""
            return f"Docker cannot run {platform} containers{suffix}"
    return None


_DOCKER_REASONS = {}


def cached_docker_reason(platform):
    if platform not in _DOCKER_REASONS:
        _DOCKER_REASONS[platform] = docker_unavailable_reason(platform)
    return _DOCKER_REASONS[platform]


BATCH_RUNNER = (
    "cd /work && for exe in *.exe; do name=${exe%.exe}; "
    "timeout 20 ./$exe 3>$name.state >$name.stdout 2>$name.stderr; "
    "echo $? >$name.status; done"
)


def run_native_batch(target, work_dir, names):
    """Run work_dir/<name>.exe for every name in one container.

    Returns {name: (status, stdout, stderr, snapshot path)}.
    """
    platform = NATIVE_TARGETS[target]["platform"]
    result = subprocess.run(
        [
            "docker", "run", "--rm", "--quiet", "--platform", platform,
            "--volume", f"{work_dir}:/work", DOCKER_IMAGE, "sh", "-c", BATCH_RUNNER,
        ],
        capture_output=True,
        text=True,
        timeout=120 + 20 * len(names),
        check=False,
    )
    if result.returncode != 0:
        raise AssertionError(f"{target} batch runner failed: {result.stderr}")
    outcomes = {}
    for name in names:
        outcomes[name] = (
            int((work_dir / f"{name}.status").read_text()),
            (work_dir / f"{name}.stdout").read_bytes().decode("utf-8", errors="replace"),
            (work_dir / f"{name}.stderr").read_bytes().decode("utf-8", errors="replace"),
            work_dir / f"{name}.state",
        )
    return outcomes


# ---------------------------------------------------------------------------
# Shared assertions
# ---------------------------------------------------------------------------

class StateAssertions:
    def assert_python_matches(self, label, script, expected):
        result = run_python(script)
        self.assertEqual(
            result.stderr, expected["stderr"], f"{label}: Python emulator stderr"
        )
        stdout, r0, registers, rc, storage = read_python_state(result.stdout)
        self.assert_common_state(label, "Python", result.returncode, stdout, registers, rc,
                                 storage, expected, data_base=0)
        self.assertEqual(r0, registers["R0"], f"{label}: Python return code line")
        return result

    def assert_common_state(self, label, target, status, stdout, registers, rc, storage,
                            expected, data_base):
        if "exit_status" in expected:
            self.assertEqual(status, expected["exit_status"], f"{label}: {target} exit status")
        self.assertEqual(stdout, expected["stdout"], f"{label}: {target} program output")
        self.assertFalse(
            set(expected["registers"]) - {f"R{index}" for index in range(16)},
            f"{label}: unknown register in expected results",
        )
        for name in expected["registers"]:
            self.assertEqual(
                registers[name],
                expected_register(expected, name, data_base),
                f"{label}: {target} final {name}",
            )
        if "rc" in expected:
            self.assertEqual(rc, expected["rc"], f"{label}: {target} final Rc")
        self.assertEqual(storage.hex(), expected["storage_hex"], f"{label}: {target} final storage")

    def assert_native_matches(self, label, target, executable, outcome, expected):
        status, stdout, stderr, snapshot = outcome
        self.assertEqual(stderr, expected["stderr"], f"{label}: {target} stderr")
        self.assertTrue(snapshot.is_file() and snapshot.stat().st_size,
                        f"{label}: {target} wrote no state snapshot")
        registers, rc, storage = read_snapshot(snapshot)
        data_base, _ = read_writable_segment(executable, NATIVE_TARGETS[target]["elf_machine"])
        self.assert_common_state(
            label, target, status, stdout,
            {f"R{index}": value for index, value in enumerate(registers)},
            rc, storage, expected, data_base,
        )


# ---------------------------------------------------------------------------
# Fixture corpus
# ---------------------------------------------------------------------------

class FixtureCorpusTests(unittest.TestCase):
    def test_fixture_corpus_has_expected_results(self):
        self.assertTrue(FIXTURE_SOURCES, "No emitter fixtures found")
        for source in FIXTURE_SOURCES:
            label = fixture_label(source)
            with self.subTest(fixture=label):
                expected_file = source.with_suffix(".expected.json")
                self.assertTrue(expected_file.is_file(), f"Missing results: {expected_file.name}")
                load_expected(source)

    def test_expected_results_match_spec_reference(self):
        """Every runtime expectation must agree with the independent SPEC interpreter."""
        for source in runtime_fixtures():
            label = fixture_label(source)
            with self.subTest(fixture=label):
                try:
                    computed = spec_reference.run_source(source.read_text())
                except spec_reference.UndefinedBehavior as error:
                    self.fail(f"{label} depends on behavior the SPEC leaves undefined: {error}")
                except spec_reference.OutOfBounds as error:
                    self.fail(
                        f"{label} stops on an out-of-bounds access ({error}); add it to "
                        "RUNTIME_BOUNDS_PROGRAMS instead"
                    )
                self.assertEqual(load_expected(source), computed)

    def test_runtime_bounds_programs_match_spec_reference(self):
        """The bounds programs must stop, or not, exactly where the SPEC says."""
        for name, (text, trapped) in RUNTIME_BOUNDS_PROGRAMS.items():
            with self.subTest(program=name):
                try:
                    results = spec_reference.run_source(text)
                except spec_reference.OutOfBounds as error:
                    self.assertTrue(trapped, f"SPEC stops {name}: {error}")
                    self.assertEqual(error.stdout, "")
                else:
                    self.assertFalse(trapped, f"SPEC does not stop {name}")
                    self.assertEqual(results["stdout"], RUNTIME_BOUNDS_STDOUT.get(name, ""))


# ---------------------------------------------------------------------------
# Compiler command line and diagnostics
# ---------------------------------------------------------------------------

class CompilerInterfaceTests(unittest.TestCase):
    def test_default_output_paths(self):
        expectations = {"python": ".py", "x86": ".out", "arm": ".out"}
        for target, suffix in expectations.items():
            with self.subTest(target=target), tempfile.TemporaryDirectory() as temp_dir:
                source = Path(temp_dir) / "program.sasm"
                source.write_text(".CODE\nLI R0, d42\nEXIT\n")
                result = compile_program(target, source)
                self.assertEqual(result.returncode, 0, result.stderr)
                output = source.with_suffix(suffix)
                self.assertTrue(output.is_file(), f"{target} did not write {output.name}")
                if target != "python":
                    self.assertNotEqual(output.stat().st_mode & 0o111, 0)
                    read_writable_segment(output, NATIVE_TARGETS[target]["elf_machine"])

    def test_state_snapshot_options(self):
        with tempfile.TemporaryDirectory() as temp_dir:
            source = Path(temp_dir) / "program.sasm"
            source.write_text(".CODE\nEXIT\n")
            for target, details in NATIVE_TARGETS.items():
                flag = details["state_flag"]
                for fd in ("0", "1", "2", "-1"):
                    with self.subTest(target=target, fd=fd):
                        output = Path(temp_dir) / f"{target}-{fd}.out"
                        result = subprocess.run(
                            [str(COMPILER), "--emit", target, flag, fd, "-o", str(output), str(source)],
                            capture_output=True, text=True, timeout=15, check=False,
                        )
                        self.assertNotEqual(result.returncode, 0, "SPEC requires fd 3 or higher")
                        self.assertFalse(output.exists())
                for other in ("python", "x86", "arm"):
                    if other == target:
                        continue
                    with self.subTest(flag=flag, emit=other):
                        result = subprocess.run(
                            [str(COMPILER), "--emit", other, flag, "3", "-o",
                             str(Path(temp_dir) / "wrong"), str(source)],
                            capture_output=True, text=True, timeout=15, check=False,
                        )
                        self.assertNotEqual(result.returncode, 0)

    def test_emitters_reject_statically_invalid_fixtures(self):
        for source in FIXTURE_SOURCES:
            expected_error = load_expected(source).get("compile_error")
            if not expected_error:
                continue
            label = fixture_label(source)
            # Fixture messages are written for x86; other emitters use their own name.
            neutral_error = re.sub(r"^x86\s+", "", expected_error, count=1)
            for target in ("python", "x86", "arm"):
                with self.subTest(fixture=label, target=target):
                    with tempfile.TemporaryDirectory() as temp_dir:
                        output = Path(temp_dir) / "program.out"
                        result = compile_program(target, source, output)
                        self.assertNotEqual(result.returncode, 0)
                        self.assertIn(neutral_error, result.stderr)
                        self.assertIn(DIAGNOSTIC_NAMES[target], result.stderr)
                        self.assertFalse(output.exists())

    def assert_all_emitters_reject(self, cases, targets=("python", "x86", "arm")):
        with tempfile.TemporaryDirectory() as temp_dir:
            work_dir = Path(temp_dir)
            for name, (source_text, expected_error) in cases.items():
                source = work_dir / "invalid.sasm"
                source.write_text(source_text)
                for target in targets:
                    with self.subTest(case=name, target=target):
                        output = work_dir / f"program.{target}"
                        result = compile_program(target, source, output)
                        self.assertNotEqual(result.returncode, 0, f"{target} accepted {name}")
                        self.assertIn(expected_error, result.stderr)
                        self.assertFalse(output.exists())

    def test_unwritten_registers_are_not_assumed_zero(self):
        """The SPEC leaves initial values undefined, so static checks must not assume zero."""
        sources = {
            "divisor never written": ".CODE\nLI R0, d1\nDIV R0, R1\nEXIT\n",
            "signed divisor never written": ".CODE\nLI R0, d1\nDIVS R0, R15\nEXIT\n",
        }
        with tempfile.TemporaryDirectory() as temp_dir:
            for name, text in sources.items():
                source = Path(temp_dir) / "program.sasm"
                source.write_text(text)
                for target in ("python", "x86", "arm"):
                    with self.subTest(case=name, target=target):
                        result = compile_program(target, source, Path(temp_dir) / f"out.{target}")
                        self.assertEqual(result.returncode, 0, result.stderr)

    def test_emitters_reject_invalid_memory_widths(self):
        cases = {}
        for opcode in ("LMU", "LMS", "ST"):
            for width in ("d0", "d9", "d-1"):
                cases[f"{opcode} width {width}"] = (
                    f".DATA\nVALUE d0\n.CODE\n{opcode} R0, VALUE, {width}\nEXIT\n",
                    "size must be between 1 and 8 bytes",
                )
        self.assert_all_emitters_reject(cases)

    def test_emitters_reject_out_of_range_shifts(self):
        cases = {}
        for opcode in ("LSH", "RSH", "RSHS"):
            for shift in ("d64", "d-1", "d1000"):
                cases[f"{opcode} {shift}"] = (
                    f".CODE\n{opcode} R1, {shift}\nEXIT\n",
                    "hift must be between 0 and 63",
                )
        self.assert_all_emitters_reject(cases)

    def test_emitters_reject_invalid_condition_codes(self):
        cases = {
            "single digit": (".CODE\nX BRC X, 2\nEXIT\n", "BRC condition"),
            "out of range immediate": (".CODE\nX BRC X, d4\nEXIT\n", "BRC"),
        }
        self.assert_all_emitters_reject(cases)

    def test_native_emitters_reject_registers_outside_simpleasm_range(self):
        cases = {
            "R16 instruction operand": (".CODE\nLI R16, d1\nEXIT\n", "register"),
            "condition register as general register": (
                ".CODE\nLI Rc, d1\nEXIT\n",
                "must be a general register",
            ),
        }
        self.assert_all_emitters_reject(cases, targets=("x86", "arm"))

    # The SPEC only allows R0-R15 as Rx/Ry operands and address bases.
    def test_all_emitters_reject_condition_register_operands(self):
        cases = {
            "LR source": (".CODE\nLR R0, Rc\nEXIT\n", "register"),
            "CMP operand": (".CODE\nCMP Rc, R0\nEXIT\n", "register"),
            "address base": (".CODE\nLA R0, [Rc]\nEXIT\n", "register"),
            "LI destination": (".CODE\nLI Rc, d1\nEXIT\n", "register"),
        }
        self.assert_all_emitters_reject(cases)


# ---------------------------------------------------------------------------
# Runtime: fixtures
# ---------------------------------------------------------------------------

# Runtime out-of-bounds accesses. The SPEC's "Memory Bounds" section requires
# every target to stop such a program with status 1 before touching memory
# outside program storage, and spec_reference.py raises OutOfBounds for them.
# Their final state is not observable, so they are checked here rather than as
# fixtures with expected JSON. Each access
# follows a label so that its address is unknown to the static checks. The
# in-bounds programs sit right at the edges of storage and must run normally.
# Every program first fills R9-R15 (the native spill slots) and Rc, which sit
# just after storage on both native targets, so a stray access that reached
# them would show up as a changed register.
NATIVE_BOUNDS_MESSAGE = "SimpleASM memory access out of bounds\n"
_BOUNDS_PROLOGUE = (
    ".DATA\nCELL x4141414141414141\n.CODE\n"
    "LI R9, d5\nLI R10, d6\nLI R11, d7\nLI R12, d8\nLI R13, d9\n"
    "LI R14, d10\nLI R15, d11\nLI R1, d1\nLI R2, d2\nCMP R1, R2\n"
    "LA R3, CELL\nLI R4, d-1\n"
)
RUNTIME_BOUNDS_PROGRAMS = {
    # name: (source, stops with an out-of-bounds error)
    "store_past_end_loop": (
        _BOUNDS_PROLOGUE + "LI R5, d0\n"
        "LOOP ADDI R3, d8\nST R4, [R3], d8\nADDI R5, d1\n"
        "LI R6, d12\nCMP R5, R6\nBRC LOOP, 01\n"
        "LI R1, d1\nLI R2, d2\nCMP R1, R2\nEXIT\n",
        True,
    ),
    "store_straddles_end": (_BOUNDS_PROLOGUE + "L ST R4, [R3 + d4], d8\nEXIT\n", True),
    "store_one_byte_past_end": (_BOUNDS_PROLOGUE + "L ST R4, [R3 + d8], d1\nEXIT\n", True),
    "store_before_start": (_BOUNDS_PROLOGUE + "L ST R4, [R3 - d1], d1\nEXIT\n", True),
    "load_past_end": (_BOUNDS_PROLOGUE + "L LMU R6, [R3 + d1], d8\nEXIT\n", True),
    "signed_load_before_start": (_BOUNDS_PROLOGUE + "L LMS R6, [R3 - d8], d8\nEXIT\n", True),
    "text_past_end": (_BOUNDS_PROLOGUE + "L WRTE [R3 + d8]\nEXIT\n", True),
    "store_last_byte": (_BOUNDS_PROLOGUE + "L ST R4, [R3 + d7], d1\nEXIT\n", False),
    "load_whole_storage": (_BOUNDS_PROLOGUE + "L LMU R6, [R3], d8\nEXIT\n", False),
    # The text has no terminator inside storage, so output stops at its end.
    "text_runs_to_end": (_BOUNDS_PROLOGUE + "L WRTE [R3 + d2]\nEXIT\n", False),
}
RUNTIME_BOUNDS_STDOUT = {"text_runs_to_end": "AAAAAA"}


class PythonRuntimeTests(StateAssertions, unittest.TestCase):
    def test_runtime_fixtures(self):
        for source in runtime_fixtures():
            label = fixture_label(source)
            with self.subTest(fixture=label), tempfile.TemporaryDirectory() as temp_dir:
                script = Path(temp_dir) / "program.py"
                compiled = compile_program("python", source, script)
                self.assertEqual(compiled.returncode, 0, compiled.stderr)
                self.assert_python_matches(label, script, load_expected(source))


    def test_runtime_out_of_bounds_accesses_stop_the_program(self):
        for name, (text, trapped) in RUNTIME_BOUNDS_PROGRAMS.items():
            with self.subTest(program=name), tempfile.TemporaryDirectory() as temp_dir:
                source = Path(temp_dir) / f"{name}.sasm"
                source.write_text(text)
                script = Path(temp_dir) / f"{name}.py"
                compiled = compile_program("python", source, script)
                self.assertEqual(compiled.returncode, 0, compiled.stderr)
                result = run_python(script)
                if trapped:
                    self.assertEqual(result.returncode, 1)
                    self.assertRegex(
                        result.stderr.strip().splitlines()[-1],
                        r"^IndexError: SimpleASM (memory access|text address) out of bounds$",
                    )
                    self.assertNotIn("Return code (R0)", result.stdout)
                else:
                    self.assertEqual(result.returncode, 0, result.stderr)
                    stdout, _, registers, rc, _ = read_python_state(result.stdout)
                    self.assertEqual(stdout, RUNTIME_BOUNDS_STDOUT.get(name, ""))
                    self.assertEqual(
                        [registers[f"R{index}"] for index in range(9, 16)],
                        [5, 6, 7, 8, 9, 10, 11],
                    )
                    self.assertEqual(rc, 1)


class NativeRuntimeMixin(StateAssertions):
    target = None

    def setUp(self):
        reason = cached_docker_reason(NATIVE_TARGETS[self.target]["platform"])
        if reason:
            self.skipTest(reason)

    def test_runtime_fixtures(self):
        sources = runtime_fixtures()
        with tempfile.TemporaryDirectory(prefix=f"simpleasm-{self.target}-") as temp_dir:
            work_dir = Path(temp_dir)
            names = {}
            for index, source in enumerate(sources):
                name = f"f{index:03d}"
                compiled = compile_program(
                    self.target, source, work_dir / f"{name}.exe", state_snapshot=True
                )
                self.assertEqual(compiled.returncode, 0, f"{fixture_label(source)}: {compiled.stderr}")
                names[name] = source
            outcomes = run_native_batch(self.target, work_dir, list(names))
            for name, source in names.items():
                label = fixture_label(source)
                with self.subTest(fixture=label):
                    self.assert_native_matches(
                        label, self.target, work_dir / f"{name}.exe", outcomes[name],
                        load_expected(source),
                    )

    def test_random_programs(self):
        programs = generate_programs(FUZZ_SEED, FUZZ_COUNT)
        with tempfile.TemporaryDirectory(prefix=f"simpleasm-{self.target}-fuzz-") as temp_dir:
            work_dir = Path(temp_dir)
            for name, (text, _) in programs.items():
                source = work_dir / f"{name}.sasm"
                source.write_text(text)
                compiled = compile_program(
                    self.target, source, work_dir / f"{name}.exe", state_snapshot=True
                )
                self.assertEqual(compiled.returncode, 0, f"{name}: {compiled.stderr}\n{text}")
            outcomes = run_native_batch(self.target, work_dir, list(programs))
            for name, (text, expected) in programs.items():
                with self.subTest(program=name, seed=FUZZ_SEED):
                    self.assert_native_matches(
                        f"{name} (seed {FUZZ_SEED})\n{text}", self.target,
                        work_dir / f"{name}.exe", outcomes[name], expected,
                    )

    def test_runtime_out_of_bounds_accesses_stop_the_program(self):
        programs = {
            name: (text, trapped)
            for name, (text, trapped) in RUNTIME_BOUNDS_PROGRAMS.items()
        }
        with tempfile.TemporaryDirectory(prefix=f"simpleasm-{self.target}-bounds-") as temp_dir:
            work_dir = Path(temp_dir)
            for name, (text, _) in programs.items():
                source = work_dir / f"{name}.sasm"
                source.write_text(text)
                compiled = compile_program(
                    self.target, source, work_dir / f"{name}.exe", state_snapshot=True
                )
                self.assertEqual(compiled.returncode, 0, f"{name}: {compiled.stderr}")
            outcomes = run_native_batch(self.target, work_dir, list(programs))
            for name, (_, trapped) in programs.items():
                status, stdout, stderr, snapshot = outcomes[name]
                with self.subTest(program=name):
                    if trapped:
                        self.assertEqual(status, 1)
                        self.assertEqual(stderr, NATIVE_BOUNDS_MESSAGE)
                        self.assertEqual(stdout, "")
                        self.assertEqual(snapshot.read_bytes(), b"")
                    else:
                        self.assertEqual(status, 0, stderr)
                        self.assertEqual(stderr, "")
                        self.assertEqual(stdout, RUNTIME_BOUNDS_STDOUT.get(name, ""))
                        registers, rc, _ = read_snapshot(snapshot)
                        self.assertEqual(list(registers[9:16]), [5, 6, 7, 8, 9, 10, 11])
                        self.assertEqual(rc, 1)


class X86RuntimeTests(NativeRuntimeMixin, unittest.TestCase):
    target = "x86"


class ArmRuntimeTests(NativeRuntimeMixin, unittest.TestCase):
    target = "arm"


# ---------------------------------------------------------------------------
# Runtime: random programs
# ---------------------------------------------------------------------------

INTERESTING_VALUES = [
    0, 1, 2, 3, 7, 255, 256, 0x7FFF, 0x8000, 0xFFFF, 0x7FFFFFFF, 0x80000000,
    0xFFFFFFFF, 0x100000000, 0x7FFFFFFFFFFFFFFF, -1, -2, -128, -32768,
    -(1 << 31), -(1 << 63),
]


def random_immediate(rng):
    choice = rng.random()
    if choice < 0.5:
        value = rng.choice(INTERESTING_VALUES) + rng.choice((0, 0, -1, 1))
    elif choice < 0.8:
        value = rng.randint(-1000, 1000)
    else:
        value = rng.randint(-(1 << 63), (1 << 63) - 1)
    value = max(-(1 << 63), min((1 << 63) - 1, value))
    if rng.random() < 0.3:
        # Hex and binary immediates may use the full unsigned 64-bit range.
        value &= spec_reference.MASK64
        return f"x{value:X}" if rng.random() < 0.5 else f"b{value:b}"
    return f"d{value}"


def generate_program(rng):
    """Build a random terminating program whose behavior the SPEC fully defines."""
    data_lines = [".DATA", "BUF d0", "BUF2 d0", "BUF3 d0", "BUF4 d0", "MSG t'fuzz!'"]
    # Registers have no defined initial value, so write every one first.
    code = [".CODE"] + [f"LI R{index}, {random_immediate(rng)}" for index in range(16)]
    buffer_size = 32
    label_count = 0
    pending_labels = []
    regs = [f"R{index}" for index in range(16)]

    def register():
        # Bias towards spilled registers, where native code generation is trickiest.
        if rng.random() < 0.5:
            return f"R{rng.randint(9, 15)}"
        return rng.choice(regs)

    for _ in range(rng.randint(10, 60)):
        roll = rng.random()
        prefix = ""
        for entry in pending_labels:
            entry[1] -= 1
        due = [entry for entry in pending_labels if entry[1] <= 0]
        if due:
            # Forward branches only, so every program terminates.
            pending_labels.remove(due[0])
            prefix = due[0][0] + " "
        x, y = register(), register()
        if roll < 0.15:
            code.append(f"{prefix}LI {x}, {random_immediate(rng)}")
        elif roll < 0.55:
            op = rng.choice(["ADD", "SUB", "AND", "OR", "XOR", "MUL", "MULS", "LR"])
            code.append(f"{prefix}{op} {x}, {y}")
        elif roll < 0.62:
            op = rng.choice(["DIV", "DIVS"])
            # Force a non-zero divisor without fixing its value.
            scratch = register()
            code.append(f"{prefix}LI {scratch}, d1")
            code.append(f"OR {y}, {scratch}")
            code.append(f"{op} {x}, {y}")
        elif roll < 0.70:
            op = rng.choice(["ADDI", "SUBI"])
            code.append(f"{prefix}{op} {x}, {random_immediate(rng)}")
        elif roll < 0.78:
            op = rng.choice(["LSH", "RSH", "RSHS"])
            code.append(f"{prefix}{op} {x}, d{rng.choice([0, 1, 7, 31, 32, 33, 62, 63, rng.randint(0, 63)])}")
        elif roll < 0.88:
            width = rng.randint(1, 8)
            offset = rng.randint(0, buffer_size - width)
            op = rng.choice(["ST", "LMU", "LMS"])
            if rng.random() < 0.5:
                address = f"BUF + d{offset}" if offset else "BUF"
            else:
                base = register()
                while base == x:
                    base = register()
                if rng.random() < 0.3:
                    # Negative displacement: point past the target and step back.
                    code.append(f"{prefix}LA {base}, BUF + d{offset + 1}")
                    address = f"[{base} - d1]"
                else:
                    split = rng.randint(0, offset)
                    code.append(f"{prefix}LA {base}, BUF + d{split}")
                    displacement = offset - split
                    address = f"[{base} + d{displacement}]" if displacement else f"[{base}]"
                prefix = ""
            code.append(f"{prefix}{op} {x}, {address}, d{width}")
            if address.startswith("["):
                # Addresses differ between emitters, so overwrite the base afterwards.
                base = address[1:].split()[0].rstrip("]")
                if base != x or op == "ST":
                    code.append(f"LI {base}, {random_immediate(rng)}")
        elif roll < 0.97:
            op = rng.choice(["CMP", "CMPS"])
            label_count += 1
            label = f"L{label_count}"
            code.append(f"{prefix}{op} {x}, {y}")
            code.append(f"BRC {label}, {rng.choice(['00', '01', '10', '11'])}")
            pending_labels.append([label, rng.randint(1, 6)])
        else:
            code.append(f"{prefix}WRTE MSG + d{rng.randint(0, 5)}")

    for label, _ in pending_labels:
        code.append(f"{label} LR R0, R0")
    if rng.random() < 0.8:
        code.append("EXIT")
    return "\n".join(data_lines + code) + "\n"


def generate_programs(seed, count):
    rng = random.Random(seed)
    programs = {}
    while len(programs) < count:
        text = generate_program(rng)
        try:
            expected = spec_reference.run_source(text, step_limit=10_000)
        except (spec_reference.UndefinedBehavior, spec_reference.OutOfBounds):
            # Out-of-bounds stops are covered by RUNTIME_BOUNDS_PROGRAMS; the
            # random-program checks compare final state, which they lack.
            continue
        programs[f"p{len(programs):03d}"] = (text, expected)
    return programs


class PythonRandomProgramTests(StateAssertions, unittest.TestCase):
    def test_random_programs(self):
        programs = generate_programs(FUZZ_SEED, FUZZ_COUNT)
        with tempfile.TemporaryDirectory(prefix="simpleasm-python-fuzz-") as temp_dir:
            work_dir = Path(temp_dir)
            for name, (text, expected) in programs.items():
                with self.subTest(program=name, seed=FUZZ_SEED):
                    source = work_dir / f"{name}.sasm"
                    source.write_text(text)
                    script = work_dir / f"{name}.py"
                    compiled = compile_program("python", source, script)
                    self.assertEqual(compiled.returncode, 0, f"{compiled.stderr}\n{text}")
                    self.assert_python_matches(f"{name} (seed {FUZZ_SEED})\n{text}", script, expected)


# ---------------------------------------------------------------------------

def main():
    if not COMPILER.is_file():
        print("Build SimpleASM/compile before running this harness", file=sys.stderr)
        return 1
    suite = unittest.defaultTestLoader.loadTestsFromModule(sys.modules[__name__])
    result = unittest.TextTestRunner(verbosity=2, stream=sys.stdout).run(suite)
    docker_skip_reasons = sorted({
        reason
        for _, reason in result.skipped
        if reason.startswith(("Docker is required", "Docker is unavailable", "Docker cannot", "Docker could"))
    })
    if docker_skip_reasons:
        print("Docker unavailable; some native runtime tests were skipped:")
        for reason in docker_skip_reasons:
            print(f"  {reason}")
    return 0 if result.wasSuccessful() else 1


if __name__ == "__main__":
    raise SystemExit(main())
