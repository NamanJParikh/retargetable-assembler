"""Independent SimpleASM reference interpreter written from SimpleASM/SPEC.md.

This module deliberately shares no code with compiler.cpp. It is used by the
test harness as an oracle: every runtime fixture's ``.expected.json`` must
match what this interpreter computes, and randomly generated programs are run
through it and through the emitters.

Semantics follow the SPEC. Where the SPEC leaves behavior undefined, this
interpreter raises ``UndefinedBehavior`` instead of picking an answer, so a
fixture can never silently depend on unspecified behavior:

* runtime division by zero;
* data addresses used in ways whose result depends on where storage is placed
  (for example multiplying an address, comparing it with a number, or storing
  it to memory). Addresses are tracked as offsets into storage, so fixtures
  remain portable between the Python emulator (offsets) and the native
  emitters (absolute virtual addresses).

* reading a register, or Rc, before the program has written it (the SPEC
  does not define initial values, even though the emitters zero registers);
* the exit status when R0 was never written.

Values the program never defines are left out of the expected results.

A runtime out-of-bounds access is defined by the SPEC: the program stops with
exit status 1 and its final state is not observable. The interpreter raises
``OutOfBounds`` for it, carrying the standard output written before the stop.

Run it directly to print the expected-results JSON for a program:

    python3 spec_reference.py path/to/program.sasm
"""
import json
import re
import sys

MASK64 = (1 << 64) - 1
SIGN64 = 1 << 63

OPCODES = {
    "DEF", "LI", "LR", "LA", "LMU", "LMS", "ST", "AND", "OR", "XOR", "LSH",
    "RSH", "RSHS", "ADD", "ADDI", "SUB", "SUBI", "MUL", "MULS", "DIV", "DIVS",
    "CMP", "CMPS", "BRU", "BRC", "EXIT", "WRTE",
}

LABEL_RE = re.compile(r"^[A-Z][A-Z0-9_]*$")
REGISTER_RE = re.compile(r"^R(0|[1-9]|1[0-5])$")


class SpecError(Exception):
    """The program is invalid according to the SPEC."""


class UndefinedBehavior(Exception):
    """The program does something whose result the SPEC does not define."""


class OutOfBounds(Exception):
    """The program stopped with status 1 on an out-of-bounds access (SPEC "Memory Bounds")."""

    exit_status = 1

    def __init__(self, message, stdout):
        super().__init__(message)
        self.stdout = stdout


class StepLimitExceeded(Exception):
    """The program ran longer than the configured step limit."""


def to_signed(value):
    value &= MASK64
    return value - (1 << 64) if value & SIGN64 else value


def parse_immediate(token):
    if not token:
        raise SpecError("empty immediate")
    prefix, body = token[0], token[1:]
    if prefix == "t":
        if len(body) < 2 or body[0] != "'" or body[-1] != "'":
            raise SpecError(f"malformed text immediate: {token}")
        return ("text", body[1:-1].encode("utf-8"))
    base = {"d": 10, "b": 2, "x": 16}.get(prefix)
    if base is None:
        raise SpecError(f"invalid immediate prefix: {token}")
    negative = body.startswith("-")
    digits = body[1:] if negative else body
    if not digits:
        raise SpecError(f"invalid numeric immediate: {token}")
    try:
        value = int(digits, base)
    except ValueError as error:
        raise SpecError(f"invalid numeric immediate: {token}") from error
    if negative:
        value = -value
    if not -(1 << 63) <= value <= MASK64:
        raise SpecError(f"immediate does not fit in 64 bits: {token}")
    return ("number", value & MASK64)


def split_operands(text):
    operands, current, quoted = [], [], False
    for char in text:
        if char == "'":
            quoted = not quoted
        if char == "," and not quoted:
            operands.append("".join(current).strip())
            current = []
        else:
            current.append(char)
    tail = "".join(current).strip()
    if tail or operands:
        operands.append(tail)
    return operands


def parse_register(token):
    if not REGISTER_RE.match(token):
        raise SpecError(f"not a general register: {token}")
    return int(token[1:])


def parse_displacement(sign, token):
    kind, value = parse_immediate(token)
    if kind != "number":
        raise SpecError("address displacement must be numeric")
    value = to_signed(value)
    return value if sign == "+" else -value


def parse_address(token):
    token = token.strip()
    if token.startswith("["):
        if not token.endswith("]"):
            raise SpecError(f"malformed address: {token}")
        inner = token[1:-1].strip()
        match = re.match(r"^(R\d+)\s*(?:([+-])\s*(\S+))?$", inner)
        if not match:
            raise SpecError(f"malformed address: {token}")
        displacement = parse_displacement(match.group(2), match.group(3)) if match.group(2) else 0
        return ("register", parse_register(match.group(1)), displacement)
    match = re.match(r"^([A-Z][A-Z0-9_]*)\s*(?:([+-])\s*(\S+))?$", token)
    if not match:
        raise SpecError(f"malformed address: {token}")
    displacement = parse_displacement(match.group(2), match.group(3)) if match.group(2) else 0
    return ("label", match.group(1), displacement)


def parse_program(source):
    """Return (storage bytearray, data label offsets, code list, code labels)."""
    data_entries = []  # (label, kind, value)
    code = []  # (opcode, operand strings)
    code_labels = {}
    all_labels = set()
    section = None

    def claim(label):
        if not LABEL_RE.match(label):
            raise SpecError(f"invalid label: {label}")
        if label in all_labels:
            raise SpecError(f"duplicate label: {label}")
        all_labels.add(label)

    for raw_line in source.splitlines():
        line = raw_line.strip()
        if not line or line.startswith("*"):
            continue
        if line in (".DATA", ".CODE"):
            section = line
            continue
        if section is None:
            raise SpecError(f"content before a section declaration: {line}")
        if section == ".DATA":
            parts = line.split(None, 1)
            if len(parts) != 2:
                raise SpecError(f"malformed data entry: {line}")
            claim(parts[0])
            data_entries.append((parts[0],) + parse_immediate(parts[1].strip()))
            continue

        parts = line.split(None, 1)
        label = None
        if parts[0] not in OPCODES:
            label = parts[0]
            claim(label)
            parts = parts[1].split(None, 1) if len(parts) > 1 else []
            if not parts or parts[0] not in OPCODES:
                raise SpecError(f"unknown opcode in: {line}")
        opcode = parts[0]
        operands = split_operands(parts[1]) if len(parts) > 1 else []
        if opcode == "DEF":
            if len(operands) != 1:
                raise SpecError("DEF requires one immediate")
            data_entries.append((label or "",) + parse_immediate(operands[0]))
            continue
        if label:
            code_labels[label] = len(code)
        code.append((opcode, operands))

    storage = bytearray()
    data_labels = {}
    for label, kind, value in data_entries:
        if label:
            data_labels[label] = len(storage)
        if kind == "text":
            storage += value + b"\0"
        else:
            storage += value.to_bytes(8, "little")
    return storage, data_labels, code, code_labels


class Value:
    """A 64-bit register value, optionally known to be a storage address."""

    __slots__ = ("bits", "is_address")

    def __init__(self, bits, is_address=False):
        self.bits = bits & MASK64
        self.is_address = is_address


class Machine:
    def __init__(self, source, step_limit=1_000_000):
        self.storage, self.data_labels, self.code, self.code_labels = parse_program(source)
        self.registers = [None] * 16
        self.rc = None
        self.stdout = bytearray()
        self.step_limit = step_limit

    # Operand helpers -----------------------------------------------------
    def operands(self, operands, count, opcode):
        if len(operands) != count:
            raise SpecError(f"{opcode} requires {count} operands")
        return operands

    def number(self, token):
        kind, value = parse_immediate(token)
        if kind != "number":
            raise SpecError(f"numeric immediate required: {token}")
        return value

    def read(self, index, opcode):
        value = self.registers[index]
        if value is None:
            raise UndefinedBehavior(f"{opcode} reads R{index} before it is written")
        return value

    def plain(self, index, opcode):
        value = self.read(index, opcode)
        if value.is_address:
            raise UndefinedBehavior(
                f"{opcode} uses a storage address as a number; the result depends on "
                "where storage is placed"
            )
        return value.bits

    def resolve_address(self, token):
        address = parse_address(token)
        if address[0] == "label":
            if address[1] not in self.data_labels:
                raise SpecError(f"unknown data label: {address[1]}")
            return self.data_labels[address[1]] + address[2]
        base = self.read(address[1], "address")
        if not base.is_address:
            raise UndefinedBehavior(
                "address base register does not hold a storage address"
            )
        return to_signed(base.bits) + address[2]

    def check_range(self, offset, size):
        if offset < 0 or offset + size > len(self.storage):
            raise OutOfBounds(
                f"runtime access of {size} bytes at storage offset {offset} is out of bounds",
                self.stdout.decode("utf-8", errors="replace"),
            )

    def width(self, token):
        size = self.number(token)
        if not 1 <= size <= 8:
            raise SpecError("memory width must be between 1 and 8 bytes")
        return size

    # Execution -----------------------------------------------------------
    def run(self):
        pc, steps = 0, 0
        while 0 <= pc < len(self.code):
            steps += 1
            if steps > self.step_limit:
                raise StepLimitExceeded(f"exceeded {self.step_limit} steps")
            opcode, operands = self.code[pc]
            pc = self.execute(pc, opcode, operands)
            if pc is None:
                break
        return self

    def execute(self, pc, op, operands):
        regs = self.registers
        reg = parse_register
        next_pc = pc + 1

        if op == "LI":
            x, imm = self.operands(operands, 2, op)
            regs[reg(x)] = Value(self.number(imm))
        elif op == "LR":
            x, y = self.operands(operands, 2, op)
            source = self.read(reg(y), op)
            regs[reg(x)] = Value(source.bits, source.is_address)
        elif op == "LA":
            x, address = self.operands(operands, 2, op)
            regs[reg(x)] = Value(self.resolve_address(address), True)
        elif op in ("LMU", "LMS"):
            x, address, width = self.operands(operands, 3, op)
            size = self.width(width)
            offset = self.resolve_address(address)
            self.check_range(offset, size)
            value = int.from_bytes(
                self.storage[offset:offset + size], "little", signed=(op == "LMS")
            )
            regs[reg(x)] = Value(value)
        elif op == "ST":
            x, address, width = self.operands(operands, 3, op)
            size = self.width(width)
            index = reg(x)
            if self.read(index, op).is_address:
                raise UndefinedBehavior("storing an address writes a placement-dependent value")
            offset = self.resolve_address(address)
            self.check_range(offset, size)
            self.storage[offset:offset + size] = (
                regs[index].bits & ((1 << (8 * size)) - 1)
            ).to_bytes(size, "little")
        elif op in ("AND", "OR", "XOR", "MUL", "MULS", "DIV", "DIVS"):
            x, y = self.operands(operands, 2, op)
            a, b = self.plain(reg(x), op), self.plain(reg(y), op)
            if op == "AND":
                result = a & b
            elif op == "OR":
                result = a | b
            elif op == "XOR":
                result = a ^ b
            elif op == "MUL":
                result = a * b
            elif op == "MULS":
                result = to_signed(a) * to_signed(b)
            elif b == 0:
                raise UndefinedBehavior("runtime division by zero")
            elif op == "DIV":
                result = a // b
            else:
                sa, sb = to_signed(a), to_signed(b)
                quotient = abs(sa) // abs(sb)
                result = -quotient if (sa < 0) != (sb < 0) else quotient
            regs[reg(x)] = Value(result)
        elif op in ("ADD", "SUB"):
            x, y = self.operands(operands, 2, op)
            left, right = self.read(reg(x), op), self.read(reg(y), op)
            if op == "ADD":
                if left.is_address and right.is_address:
                    raise UndefinedBehavior("adding two addresses")
                regs[reg(x)] = Value(left.bits + right.bits, left.is_address or right.is_address)
            else:
                if right.is_address and not left.is_address:
                    raise UndefinedBehavior("subtracting an address from a number")
                # address - address is a plain distance; address - number is an address.
                regs[reg(x)] = Value(
                    left.bits - right.bits, left.is_address and not right.is_address
                )
        elif op in ("ADDI", "SUBI"):
            x, imm = self.operands(operands, 2, op)
            value = self.number(imm)
            current = self.read(reg(x), op)
            bits = current.bits + value if op == "ADDI" else current.bits - value
            regs[reg(x)] = Value(bits, current.is_address)
        elif op in ("LSH", "RSH", "RSHS"):
            x, imm = self.operands(operands, 2, op)
            shift = to_signed(self.number(imm))
            if not 0 <= shift <= 63:
                raise SpecError("shift amount must be between 0 and 63")
            value = self.plain(reg(x), op)
            if op == "LSH":
                result = value << shift
            elif op == "RSH":
                result = value >> shift
            else:
                result = to_signed(value) >> shift
            regs[reg(x)] = Value(result)
        elif op in ("CMP", "CMPS"):
            x, y = self.operands(operands, 2, op)
            left, right = self.read(reg(x), op), self.read(reg(y), op)
            if left.is_address != right.is_address:
                raise UndefinedBehavior("comparing an address with a number")
            a, b = left.bits, right.bits
            if op == "CMPS":
                a, b = to_signed(a), to_signed(b)
            self.rc = 0 if a == b else (1 if a < b else 2)
        elif op == "BRU":
            (label,) = self.operands(operands, 1, op)
            if label not in self.code_labels:
                raise SpecError(f"unknown code label: {label}")
            next_pc = self.code_labels[label]
        elif op == "BRC":
            label, condition = self.operands(operands, 2, op)
            if label not in self.code_labels:
                raise SpecError(f"unknown code label: {label}")
            # The SPEC writes condition codes as two binary digits (00, 01, 10);
            # a numeric immediate from 0 to 3 names the same codes.
            if re.match(r"^[01]{2}$", condition):
                code = int(condition, 2)
            else:
                code = self.number(condition)
                if code > 3:
                    raise SpecError(f"condition code out of range: {condition}")
            if self.rc is None:
                raise UndefinedBehavior("BRC tests Rc before any comparison sets it")
            if self.rc == code:
                next_pc = self.code_labels[label]
        elif op == "WRTE":
            (address,) = self.operands(operands, 1, op)
            offset = self.resolve_address(address)
            self.check_range(offset, 1)
            end = self.storage.find(b"\0", offset)
            if end < 0:
                end = len(self.storage)  # Text runs to the end of storage.
            self.stdout += self.storage[offset:end]
        elif op == "EXIT":
            self.operands(operands, 0, op)
            return None
        else:
            raise SpecError(f"unsupported opcode: {op}")
        return next_pc

    # Results -------------------------------------------------------------
    def expected_results(self):
        """Return the expected-results dict; undefined values are left out."""
        registers = {}
        for index, value in enumerate(self.registers):
            if value is None:
                continue
            if value.is_address:
                registers[f"R{index}"] = f"data+{to_signed(value.bits)}"
            else:
                registers[f"R{index}"] = value.bits
        results = {"stdout": self.stdout.decode("utf-8"), "stderr": ""}
        r0 = self.registers[0]
        if r0 is not None and not r0.is_address:
            results["exit_status"] = r0.bits & 0xFF
        results["registers"] = registers
        if self.rc is not None:
            results["rc"] = self.rc
        results["storage_hex"] = self.storage.hex()
        return results


def run_source(source, step_limit=1_000_000):
    return Machine(source, step_limit).run().expected_results()


def main(argv):
    if len(argv) != 2:
        print(__doc__.strip().splitlines()[-1].strip(), file=sys.stderr)
        return 2
    with open(argv[1], encoding="utf-8") as handle:
        results = run_source(handle.read())
    print(json.dumps(results, indent=2))
    return 0


if __name__ == "__main__":
    raise SystemExit(main(sys.argv))
