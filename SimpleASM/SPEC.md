# A Simple Assembly Language

The LLVM tutorial focuses on compiling a modern language to LLVM IR. The LLVM 
backend then handles the remaining steps of converting LLVM IR to executable 
machine code. Here, the goal is to open up the backend and compile a simple 
high-level assembly language to executable machine code for at least two modern
architectures. 

I'll first define here a simple register-based high-level assembly language.
The main goals for this language are only that it be Turing complete, easy to 
parse (since parsing is not really the focus of the backend), and be a usable
programming language. 

## Registers

Our simple machine will have 16 general purpose registers labelled R0 to R15. 
The registers will be referred to as is done here: Rx, where x is the register number. 
All general purpose registers are 64-bit. 

There is an additional 2-bit register called the conditional register, referred
to as Rc. This is used for comparisons and conditional control flow.

The initial values of R0-R15 and Rc are undefined. A program must write a
register before reading it, and must run a comparison before testing Rc with
`BRC`.

## Program Structure

Each program is made of two sections: ```.DATA``` and ```.CODE```. ```.DATA```
contains a collection of data, while ```.CODE``` contains executable instructions.
Lines are interpreted according to the most recently declared section; a
```.DATA``` or ```.CODE``` declaration must appear before any data or instruction
lines. Blank lines and lines beginning with ```*``` may appear outside sections.

Each line in ```.DATA``` is of the format ```label value```. The data section
is considered to be loaded directly into memory, and the labels can be used to
address the values. 

Each line in ```.CODE``` is of the format ```label instruction operands```. The
labels can be used for control flow to access different sections of code. Program
execution will begin at the start of ```.CODE```.

Labels must be in all caps to distinguish them from the data described below.
Every non-empty label must be unique across the entire program, including
labels in ```.DATA```, labels on code instructions, and labels attached to
```DEF``` entries. A duplicate label is an error.

## Data Formatting

Decimal values should begin with the letter ```d```.

Bit strings should begin with the letter ```b```.

Hex strings should begin with the letter ```x```.

Text strings should begin with the letter ```t```, followed by text enclosed in
single apostrophes. Whitespace inside the apostrophes is preserved (for example, 
```t'Hello world'```).

## Immediate Values

Immediate values are values defined directly in an instruction. They must follow
the same formatting conventions as above. 

Decimal, bit-string and hex values denote 64-bit values. Any value from
-2^63 to 2^64 - 1 is allowed, in any base; values from 2^63 upward are stored
as their two's-complement bit pattern, so `xFFFFFFFFFFFFFFFF` and `d-1` are the
same value. Values outside that range are an error.

## Addressing

Addresses cannot be specified explicitly as numbers: an address is always
formed from a label or from a register. A numeric address operand such as
`LMU R0, d8, d1` is an error. Addresses can use displacement with a register. Syntax for displacement is [Rx + I] or [Rx - I], 
where Rx is a register and I is an immediate value. The address is then the 
address contained in Rx adjusted by the value I as specified. Simply addressing
[Rx] takes the address to be the contents of Rx. Labels on `.DATA` entries
and on `DEF` lines can also be referenced as addresses, with or without a
displacement: `LABEL`, `LABEL + I`, or `LABEL - I`. Labels do not need to be
enclosed in brackets.

Labels on executable instructions (code labels) can only be used as branch
targets in `BRU` and `BRC`. Using a code label as an address operand, for
example in `LA`, `LMU`, `LMS`, `ST` or `WRTE`, is an error. Likewise, a data
or `DEF` label cannot be a branch target.

## Return Codes

The return code for the program should be loaded into R0 before using EXIT to
stop execution.

## Expected Error Handling

During code generation, statically provable out-of-bounds memory/text
accesses and division by a known zero divisor are rejected. This avoids
emitting programs whose behavior would otherwise depend on native x86 faults;
checks are conservative and do not replace runtime bounds checking. Values are
tracked only within straight-line code (labels and branches forget them) and
registers start unknown: a divisor is known after `LI`, and an address base is
known after `LA` of a data label. A program that is not rejected can still
divide by zero or access memory out of bounds at runtime. Runtime division by
zero is undefined; runtime out-of-bounds accesses are defined below.

## Memory Bounds

Program storage is exactly the bytes declared in `.DATA` and by `DEF` entries,
and it is the only memory a program can address. Every `LMU`, `LMS`, and `ST`
access, and the address that `WRTE` starts reading from, must lie entirely
inside storage.

An access that falls outside storage stops the program before any byte is read
or written, with exit status 1. Text already written to standard output stays
written. The final register and storage state of a stopped program is not
observable, and any diagnostic message is up to the implementation.

`WRTE` writes text up to its zero terminator. If storage ends before a zero
byte, `WRTE` writes the text up to the end of storage and execution continues
normally.

This is defined, rather than left undefined, so that a program's behavior never
depends on what happens to lie outside its storage. Unchecked, the same faulty
access could read garbage, silently overwrite unrelated state, or crash,
depending on the target and on how memory happens to be laid out, so a single
bug could behave differently on every target and be hard to trace. A clean,
predictable stop keeps every program's observable behavior the same on every
target and makes such bugs fail loudly at the access that caused them.

## Comments

A line can be made a comment by starting it with ```*```.

## The Stack and Function Calls

At this point, there is no stack. As such, there is no shorthand instruction for
performing function calls. 

## Instructions

| Instruction | Operands | Action |
| :--- | :---: | ---: |
| DEF | I | Defines an immediate value I at the current address |
| Load & Store | --- | --- |
| LI | Rx, I | Loads immediate value I into Rx |
| LR | Rx, Ry | Loads the contents of Ry into Rx |
| LA | Rx, Addr | Loads the address Addr into Rx |
| LMU | Rx, Addr, n | Loads n bytes from memory at Addr into Rx |
| LMS | Rx, Addr, n | Loads n bytes from memory at Addr into Rx with sign extension |
| ST | Rx, Addr, n | Stores n (least significant) bytes from Rx into memory at Addr |
| Logical Operations | --- | --- |
| AND | Rx, Ry | Loads Rx with Rx AND Ry |
| OR | Rx, Ry | Loads Rx with Rx OR Ry |
| XOR | Rx, Ry | Loads Rx with Rx XOR Ry |
| LSH | Rx, n | Left shifts the contents of Rx by n bits |
| RSH | Rx, n | Right shifts the contents of Rx by n bits |
| RSHS | Rx, n | Right shifts the contents of Rx by n bits with sign extension |
| Arithmetic Operations | --- | --- |
| ADD | Rx, Ry | Loads Rx with Rx + Ry |
| ADDI | Rx, I | Loads Rx with Rx + I, where I is an immediate value |
| SUB | Rx, Ry | Loads Rx with Rx - Ry |
| SUBI | Rx, I | Loads Rx with Rx - I, where I is an immediate value |
| MUL | Rx, Ry | Loads Rx with Rx * Ry, unsigned |
| MULS | Rx, Ry | Loads Rx with Rx * Ry, signed |
| DIV | Rx, Ry | Loads Rx with Rx / Ry using integer division, unsigned |
| DIVS | Rx, Ry | Loads Rx with Rx / Ry using integer division, signed |
| Control Flow | --- | --- |
| CMP | Rx, Ry | Sets Rc to 00 if Rx = Ry, 01 if Rx < Ry, and 10 if Rx > Ry, unsigned |
| CMPS | Rx, Ry | Sets Rc to 00 if Rx = Ry, 01 if Rx < Ry, and 10 if Rx > Ry, signed |
| BRU | Label | Unconditionally branches to Label |
| BRC | Label, CC | Branches to Label if Rc = CC |
| System Calls | --- | --- |
| EXIT | | Stops program execution |
| WRTE | Addr | Writes the text at Addr to the terminal |

## Technical Documentation

### Parser

The parser is implemented by the `Parser` class. It reads the source file one
line at a time, ignores blank lines and lines beginning with `*`, and uses the
`.DATA` and `.CODE` declarations to decide how to interpret subsequent lines.
Data entries are parsed into typed immediate values. Code lines are parsed into
instructions with an optional label and operands represented as registers,
immediates, addresses, or strings (used for values such as condition codes).
Invalid opcodes, malformed data entries, and invalid immediate or register
formats produce parser errors. Numeric immediates are parsed as 64-bit values:
anything from -2^63 to 2^64 - 1 is accepted and stored as a two's-complement
`int64_t`, and values outside that range are rejected. Labels must begin with an uppercase letter and
contain only uppercase letters, digits, or underscores. Non-comment content
before a section declaration and duplicate labels also produce parser errors.
The parser validates instruction operand counts and types and resolves data
and code label references before returning a program. Address operands must
name a `.DATA` or `DEF` label, and branch targets must name a code label.

`DEF` in the code section is treated as a data definition rather than an
executable instruction. Its immediate is appended to the program's data section;
if the `DEF` line has a label, that label is attached to the new data entry.

### Program Representation

Parsing produces a `Program` containing:

* `dataSection`: an ordered list of `DataEntry` values. Each entry has a label
  (empty for an unlabeled `DEF`) and an `Immediate`, whose type distinguishes
  decimal, binary, hexadecimal, and text values.
* `codeSection`: an ordered list of `Instruction` values. Each instruction has
  an optional label, an `Opcode`, and an ordered list of operands. An operand is
  represented by one of `Register`, `Immediate`, `Address`, or `std::string`.
  Addresses can hold a label or a base register with a displacement.
* `symbolTable`: a map from labels to numeric indices. Data labels map to their
  index in `dataSection`; code labels map to their index in `codeSection`.
  `DEF` labels map to their data index. The map does not record which section
  an index belongs to, so the index must be interpreted with the label's use.

### Initial Register State

The language leaves the initial values of R0-R15 and Rc undefined, but every
emitter starts them at zero. The native emitters keep some guest registers in
machine registers and spill the rest to zero-filled data, so zeroing the
machine-register ones as well makes the two kinds of register
indistinguishable. Programs and tests must not rely on this.

### Native Memory Layout

Both native emitters write a static ELF64 executable with two load segments.
The first, mapped read/execute at virtual address `0x400000`, holds the ELF
headers and the machine code, which starts at file offset `0x1000`. The
second, mapped read/write, starts at the first page boundary after the code
and holds, in order:

1. Program storage: the `.DATA` entries and code-section `DEF` entries, at
   offset 0.
2. Spill slots for the guest registers that have no machine register, eight
   bytes each: R9-R15 on x86-64 and R10-R15 on AArch64.
3. `Rc`, in its own eight-byte slot.
4. Internal data that programs never address: the state-snapshot buffer (only
   with `--x86-state-fd` or `--arm-state-fd`) and the out-of-bounds error
   message.

Placing storage first means a data label's storage offset is also its offset
from the start of the writable segment, so a label's address is simply the
segment's address plus that offset, with nothing in between to skip. The
Python emitter uses the same offsets as its addresses, and the tests describe
an address as `data+N` for every target. The page below storage is code or
unmapped, and the register slots follow storage, so only an access outside
storage could reach them; the runtime bounds checks below stop every such
access.

### Runtime Bounds Checks

Every emitter implements the language's memory bounds rules (see "Memory
Bounds") by checking each `LMU`, `LMS`, and `ST` access, and the start address
of each `WRTE`, against program storage before performing it. Because the
check happens first, an out-of-bounds access can never reach the native
emitters' register spill slots or condition state, which live just after
storage. On a failed check the native targets write
`SimpleASM memory access out of bounds` to standard error, skip the state
snapshot, and exit with status 1; the Python emulator raises `IndexError`,
which also exits with status 1.

### Python Emitter

The Python target emits runnable Python code for each SimpleASM instruction.
Its emulator uses 64-bit registers, a 2-bit condition register, and
little-endian byte-addressed memory. Numeric data entries occupy eight bytes;
text entries are decoded as UTF-8 terminated by zero (since UTF-8 is the modern
standard encoding). Loads, stores, and text output use those memory addresses. 
Signed arithmetic and comparisons use two's-complement register values, and 
arithmetic results wrap to 64 bits. After execution, the generated script 
prints the return code in `R0`, the values of `R0` through `R15` and `Rc`, and 
the complete storage contents as hexadecimal bytes. The process exit status is 
the low byte of `R0`.

Use `--emit python` to write the generated script beside the source file with
a `.py` extension. The output path can be overridden with `-o` or `--output`.

### x86-64 Emitter

The x86 target emits a native Linux ELF64 executable using direct x86-64 machine
code. It uses separate read/execute code and read/write data load segments.
Numeric data entries occupy eight little-endian bytes; text entries are
terminated by a zero byte. Code labels are resolved to instruction addresses,
and data-label references use RIP-relative addressing with displacements
measured from the end of each x86 instruction.

The x86-64 emitter maps SimpleASM R0-R8 directly to native registers and stores
R9-R15 in zero-initialized eight-byte slots in the writable data segment.
SimpleASM R0-R8 map, in order, to native R8, R9, R10, R12, R13, R14, R15, RBX,
and RBP. Spilled registers are loaded into reserved scratch registers for each
operation and written back when modified; address bases in spill slots are
materialized in R11.

The emitter does not use native RSP as a guest register because it is the
process stack pointer. RAX, RCX, RDX, RSI, and RDI are reserved as operation
scratch and syscall argument/result registers; division specifically uses RAX
and RDX, memory and text operations use RSI and RDI, and runtime bounds checks
use RDX and RDI (plus RCX for `WRTE`). Native RCX and R11 are
also clobbered by the Linux `SYSCALL` instruction; R11 is used only as
short-lived address scratch, never to hold a guest value across a syscall.
Runtime condition state is stored separately from x86 flags so that `Rc`
persists between instructions.

`WRTE` writes a NUL-terminated string to standard output using Linux system
calls. `EXIT`, and falling off the end of `.CODE`, terminate with the low byte
of R0 as the process status.

Use `--emit x86` to write an executable beside the source file with a `.out`
extension. Use `-o` or `--output` to select another output path. The generated
executable is for 64-bit x86 Linux systems; it is not runnable natively on
macOS or Windows.

For testing, `--x86-state-fd <fd>` enables an optional final state snapshot
written to the specified inherited file descriptor (3 or higher)
immediately before termination. The snapshot begins with the 8-byte magic `SASMST3\0`,
followed by a little-endian 64-bit storage length, sixteen little-endian 64-bit
values for R0-R15, an 8-byte little-endian condition value (`Rc`), and the
program's storage bytes in their original order. This excludes internal
register backing slots and condition-state storage. The snapshot is emitted
both for an explicit `EXIT` and when execution falls off the end of `.CODE`;
without the option, generated behavior is unchanged.

### AArch64 Emitter

The ARM target emits a native AArch64 Linux ELF64 executable with separate
read/execute code and read/write data segments. Numeric data entries occupy
eight little-endian bytes and text entries are terminated by a zero byte.
The executable is written beside the source with a `.out` extension by
default; `-o` or `--output` selects another output path.
`WRTE` writes NUL-terminated text to standard output, and `EXIT` (or falling
off the end of `.CODE`) terminates with the low byte of R0 as the process
status.

SimpleASM R0-R9 map to AArch64 X19-X28, respectively. These registers are
preserved across Linux system calls, so guest values remain intact while
`WRTE` and optional state-snapshot writes use the syscall registers. SimpleASM
R10-R15 are spilled to six zero-initialized eight-byte slots placed after the
program's declared storage in the writable data segment. Spilled values are
loaded into scratch registers for operations and stored back after
modification; spilled address bases are materialized before the memory
operation. The spill slots are not part of guest storage and are excluded from
state snapshots. X0-X17 are reserved for syscall arguments/results, operation
temporaries, and address materialization; X18 is reserved by the platform, and
X29-X30 are not used as guest registers. `Rc` is maintained separately from
the processor flags in its own writable-data slot, so it persists between
instructions.

For testing, `--arm-state-fd <fd>` enables an optional final state snapshot on
an inherited file descriptor (3 or higher). It uses the same `SASMST3\0`
binary layout as the x86 snapshot and is emitted both for an explicit `EXIT`
and when execution falls off the end of `.CODE`. It contains guest registers,
`Rc`, and the declared program storage, but not ARM spill slots or internal
condition storage. Without the option, generated behavior is unchanged.
