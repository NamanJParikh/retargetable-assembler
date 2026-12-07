#include <iostream>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>
#include <map>
#include <memory>
#include <variant>
#include <optional>
#include <cstdint>
#include <algorithm>
#include <cctype>
#include <filesystem>
#include <stdexcept>

// ============================================================================
// 1. Intermediate Representation Base Classes
// ============================================================================

// Registers
enum class Register {
    R0, R1, R2, R3, R4, R5, R6, R7, R8, R9, R10, R11, R12, R13, R14, R15,
    Rc      // condition register
};

// Value types
enum class Type {
    Decimal, Binary, Hex, Text
};

// Immediate values
struct Immediate {
    Type type = Type::Decimal;
    int64_t numericalValue = 0;
    std::string textValue;
};

// Addressing modes
struct Address {
    std::optional<std::string> label;
    std::optional<Register> baseRegister;
    int64_t displacement = 0;
};

// .DATA entries
struct DataEntry {
    std::string label;
    Immediate value;
};

// .CODE entries

enum class Opcode {
    DEF,
    // Load & Store
    LI, LR, LA, LMU, LMS, ST,
    // Logical
    AND, OR, XOR, LSH, RSH, RSHS,
    // Arithmetic
    ADD, ADDI, SUB, SUBI, MUL, MULS, DIV, DIVS,
    // Control Flow
    CMP, CMPS, BRU, BRC,
    // System Calls
    EXIT, WRTE
};

using Operand = std::variant<Register, Immediate, Address, std::string>;

struct Instruction {
    std::optional<std::string> label;
    Opcode opcode;
    std::vector<Operand> operands;
};

// Full program
struct Program {
    std::vector<DataEntry> dataSection;
    std::vector<Instruction> codeSection;
    std::map<std::string, uint64_t> symbolTable;    // For storing labels
};

// ============================================================================
// 2. Backend / Emitter Framework
// ============================================================================

enum class Architecture {
    X86,
    ARM,
    // emulator
    Python,
};

// ============================================================================
// Emitter interface and target backend classes
// ============================================================================

static std::string registerName(Register reg);
static std::string opcodeName(Opcode opcode);

class Emitter {
    public:
        virtual ~Emitter() = default;
        virtual std::vector<uint8_t> emit(const Program& program) const = 0;
};

static uint64_t addressWithDisplacement(uint64_t base, int64_t displacement) {
    return base + static_cast<uint64_t>(displacement);
}

// Rejects operations that would certainly fail when reached: division by a
// divisor known to be zero, and memory or text accesses known to fall outside
// program storage. Register values are tracked only along straight-line code;
// every label and branch forgets them. Registers start unknown because
// SimpleASM does not define their initial values. A register's numeric value
// is known after LI; its address is known (as a storage offset) after LA of a
// data label, or of a known address plus a displacement. Plain numbers are
// never treated as addresses, because programs cannot specify addresses
// explicitly.
static void rejectStaticallyInvalidOperations(
    const Program& program,
    const std::map<std::string, std::size_t>& dataLabels,
    const std::vector<uint8_t>& data,
    std::size_t programDataSize,
    const std::string& emitterName) {
    constexpr std::size_t GuestRegisterCount = 16;
    std::vector<std::optional<uint64_t>> knownNumbers(GuestRegisterCount);
    std::vector<std::optional<uint64_t>> knownAddresses(GuestRegisterCount);
    const auto forgetAll = [&]() {
        std::fill(knownNumbers.begin(), knownNumbers.end(), std::nullopt);
        std::fill(knownAddresses.begin(), knownAddresses.end(), std::nullopt);
    };
    const auto generalRegister = [](const Operand& operand) -> std::optional<std::size_t> {
        const auto* reg = std::get_if<Register>(&operand);
        if (!reg || *reg == Register::Rc) {
            return std::nullopt;
        }
        return static_cast<std::size_t>(*reg);
    };
    const auto knownAddressOf = [&](const Address& address) -> std::optional<uint64_t> {
        std::optional<uint64_t> base;
        if (address.label) {
            const auto label = dataLabels.find(*address.label);
            if (label != dataLabels.end()) {
                base = static_cast<uint64_t>(label->second);
            }
        } else if (address.baseRegister && *address.baseRegister != Register::Rc) {
            base = knownAddresses[static_cast<std::size_t>(*address.baseRegister)];
        }
        if (!base) {
            return std::nullopt;
        }
        return addressWithDisplacement(*base, address.displacement);
    };

    for (const auto& instruction : program.codeSection) {
        if (instruction.label) {
            forgetAll();
        }

        if ((instruction.opcode == Opcode::DIV || instruction.opcode == Opcode::DIVS) &&
            instruction.operands.size() == 2) {
            if (const auto divisor = generalRegister(instruction.operands[1])) {
                const auto value = knownNumbers[*divisor];
                if (value && *value == 0) {
                    throw std::invalid_argument(
                        emitterName + " division by zero is statically guaranteed");
                }
            }
        }

        if ((instruction.opcode == Opcode::LMU || instruction.opcode == Opcode::LMS ||
             instruction.opcode == Opcode::ST || instruction.opcode == Opcode::WRTE) &&
            !instruction.operands.empty()) {
            const std::size_t addressIndex =
                instruction.opcode == Opcode::WRTE ? 0 : 1;
            const auto* address = addressIndex < instruction.operands.size()
                ? std::get_if<Address>(&instruction.operands[addressIndex])
                : nullptr;
            const auto offset = address ? knownAddressOf(*address) : std::nullopt;
            if (offset) {
                bool outOfBounds = false;
                if (instruction.opcode == Opcode::WRTE) {
                    outOfBounds = *offset >= programDataSize;
                    if (!outOfBounds) {
                        const auto first =
                            data.begin() + static_cast<std::ptrdiff_t>(*offset);
                        const auto end =
                            data.begin() + static_cast<std::ptrdiff_t>(programDataSize);
                        outOfBounds = std::find(first, end, uint8_t{0}) == end;
                    }
                } else if (instruction.operands.size() > 2) {
                    const auto* width =
                        std::get_if<Immediate>(&instruction.operands[2]);
                    if (width && width->type != Type::Text &&
                        width->numericalValue >= 1 && width->numericalValue <= 8) {
                        const uint64_t size =
                            static_cast<uint64_t>(width->numericalValue);
                        outOfBounds = *offset >= programDataSize ||
                                      size > programDataSize - *offset;
                    }
                }
                if (outOfBounds) {
                    throw std::invalid_argument(
                        emitterName + (instruction.opcode == Opcode::WRTE
                            ? " text address is statically out of bounds"
                            : " memory access is statically out of bounds"));
                }
            }
        }

        if (instruction.opcode == Opcode::BRU || instruction.opcode == Opcode::BRC) {
            forgetAll();
            continue;
        }

        if (instruction.operands.empty()) {
            continue;
        }
        const auto destination = generalRegister(instruction.operands[0]);
        if (!destination || instruction.opcode == Opcode::ST ||
            instruction.opcode == Opcode::CMP || instruction.opcode == Opcode::CMPS) {
            continue;
        }
        std::optional<uint64_t> number;
        std::optional<uint64_t> addressValue;
        if (instruction.opcode == Opcode::LI && instruction.operands.size() == 2) {
            const auto* immediate = std::get_if<Immediate>(&instruction.operands[1]);
            if (immediate && immediate->type != Type::Text) {
                number = static_cast<uint64_t>(immediate->numericalValue);
            }
        } else if (instruction.opcode == Opcode::LA && instruction.operands.size() == 2) {
            if (const auto* address = std::get_if<Address>(&instruction.operands[1])) {
                addressValue = knownAddressOf(*address);
            }
        } else if (instruction.opcode == Opcode::LR && instruction.operands.size() == 2) {
            if (const auto source = generalRegister(instruction.operands[1])) {
                number = knownNumbers[*source];
                addressValue = knownAddresses[*source];
            }
        }
        knownNumbers[*destination] = number;
        knownAddresses[*destination] = addressValue;
    }
}

// ----------------------------------------------------------------------------
// Little-endian byte helpers and ELF image layout shared by the native
// (x86-64 and AArch64) code generators.
// ----------------------------------------------------------------------------

static constexpr uint16_t ElfMachineX86_64 = 0x3E;
static constexpr uint16_t ElfMachineAArch64 = 183;
static constexpr std::size_t ElfPageSize = 0x1000;

static void append32(std::vector<uint8_t>& output, uint32_t value) {
    for (unsigned int shift = 0; shift < 32; shift += 8) {
        output.push_back(static_cast<uint8_t>(value >> shift));
    }
}

static void append64(std::vector<uint8_t>& output, uint64_t value) {
    for (unsigned int shift = 0; shift < 64; shift += 8) {
        output.push_back(static_cast<uint8_t>(value >> shift));
    }
}

static void write16(std::vector<uint8_t>& output, std::size_t offset, uint16_t value) {
    for (unsigned int shift = 0; shift < 16; shift += 8) {
        output[offset + shift / 8] = static_cast<uint8_t>(value >> shift);
    }
}

static void write32(std::vector<uint8_t>& output, std::size_t offset, uint32_t value) {
    for (unsigned int shift = 0; shift < 32; shift += 8) {
        output[offset + shift / 8] = static_cast<uint8_t>(value >> shift);
    }
}

static void write64(std::vector<uint8_t>& output, std::size_t offset, uint64_t value) {
    for (unsigned int shift = 0; shift < 64; shift += 8) {
        output[offset + shift / 8] = static_cast<uint8_t>(value >> shift);
    }
}

// Written to standard error by native executables when a runtime memory or
// text access falls outside program storage, just before they exit with
// status 1. The Python emitter raises IndexError for the same accesses.
static constexpr char NativeBoundsMessage[] = "SimpleASM memory access out of bounds\n";
static constexpr std::size_t NativeBoundsMessageLength = sizeof(NativeBoundsMessage) - 1;

static std::size_t alignTo(std::size_t value, std::size_t alignment) {
    return (value + alignment - 1) & ~(alignment - 1);
}

// Builds a static ELF64 little-endian ET_EXEC image with two PT_LOAD segments:
// an RX segment covering the ELF headers and machine code, and a separate
// page-aligned RW segment for program data. Fixups that depend on
// dataFileOffset must already be resolved in code.
static std::vector<uint8_t> buildStaticElfImage(uint16_t machine, uint64_t imageBase,
                                                std::size_t codeFileOffset,
                                                std::size_t dataFileOffset,
                                                const std::vector<uint8_t>& code,
                                                const std::vector<uint8_t>& data) {
    const std::size_t fileSize = dataFileOffset + data.size();
    std::vector<uint8_t> image(fileSize, 0);

    // ELF identification: ELFCLASS64, ELFDATA2LSB, EV_CURRENT, System V ABI.
    image[0] = 0x7F;
    image[1] = 'E';
    image[2] = 'L';
    image[3] = 'F';
    image[4] = 2;
    image[5] = 1;
    image[6] = 1;
    write16(image, 16, 2); // ET_EXEC
    write16(image, 18, machine);
    write32(image, 20, 1);
    write64(image, 24, imageBase + codeFileOffset);
    write64(image, 32, 64); // Program-header table follows ELF header.
    write16(image, 52, 64);
    write16(image, 54, 56);
    write16(image, 56, 2);

    // RX load segment includes the ELF headers and machine code.
    write32(image, 64, 1); // PT_LOAD
    write32(image, 68, 5); // PF_R | PF_X
    write64(image, 72, 0);
    write64(image, 80, imageBase);
    write64(image, 88, imageBase);
    write64(image, 96, codeFileOffset + code.size());
    write64(image, 104, codeFileOffset + code.size());
    write64(image, 112, ElfPageSize);

    // Writable data is page-aligned and remains separate from code.
    const std::size_t dataHeader = 64 + 56;
    write32(image, dataHeader, 1); // PT_LOAD
    write32(image, dataHeader + 4, 6); // PF_R | PF_W
    write64(image, dataHeader + 8, dataFileOffset);
    write64(image, dataHeader + 16, imageBase + dataFileOffset);
    write64(image, dataHeader + 24, imageBase + dataFileOffset);
    write64(image, dataHeader + 32, data.size());
    write64(image, dataHeader + 40, data.size());
    write64(image, dataHeader + 48, ElfPageSize);

    std::copy(code.begin(), code.end(), image.begin() + codeFileOffset);
    std::copy(data.begin(), data.end(), image.begin() + dataFileOffset);
    return image;
}

class X86CodeGenerator {
    private:
        struct RipFixup {
            std::size_t fieldOffset;
            int64_t targetDataOffset;
            std::size_t nextInstructionOffset;
        };
        struct BranchFixup {
            std::size_t fieldOffset;
            std::string label;
        };

        // RSP and scratch registers stay reserved; R0-R8 map to native registers.
        static constexpr int DirectGuestRegisterCount = 9;
        static constexpr int GuestRegisterCount = 16;
        static constexpr int SpillAddressRegister = 11;

        const Program& program_;
        std::optional<int> stateSnapshotFd_;
        std::vector<uint8_t> code_;
        std::vector<uint8_t> data_;
        std::map<std::string, std::size_t> dataLabels_;
        std::map<std::string, std::size_t> codeLabels_;
        std::vector<RipFixup> ripFixups_;
        std::vector<BranchFixup> branchFixups_;
        std::vector<std::size_t> boundsTrapFixups_;
        std::size_t conditionOffset_ = 0;
        std::size_t programDataSize_ = 0;
        std::size_t stateSnapshotOffset_ = 0;
        std::size_t boundsMessageOffset_ = 0;
        static constexpr std::size_t CodeFileOffset = 0x1000;
        static constexpr uint64_t ImageBase = 0x400000;
        static constexpr std::size_t StateSnapshotHeaderSize = 16 + GuestRegisterCount * 8 + 8;

        static void append8(std::vector<uint8_t>& output, uint8_t value) {
            output.push_back(value);
        }

        static uint32_t signed32Bits(int64_t value, const std::string& context) {
            if (value < INT32_MIN || value > INT32_MAX) {
                throw std::invalid_argument(context + " does not fit an x86-64 signed 32-bit displacement");
            }
            return static_cast<uint32_t>(static_cast<int32_t>(value));
        }

        static void patch32(std::vector<uint8_t>& output, std::size_t offset, uint32_t value) {
            if (offset + 4 > output.size()) {
                throw std::logic_error("Invalid x86-64 fixup offset");
            }
            for (unsigned int shift = 0; shift < 32; shift += 8) {
                output[offset + shift / 8] = static_cast<uint8_t>(value >> shift);
            }
        }

        static const Operand& operandAt(const Instruction& instruction, std::size_t index) {
            if (index >= instruction.operands.size()) {
                throw std::invalid_argument(opcodeName(instruction.opcode) + " has too few operands");
            }
            return instruction.operands[index];
        }

        static void requireOperandCount(const Instruction& instruction, std::size_t count) {
            if (instruction.operands.size() != count) {
                throw std::invalid_argument(opcodeName(instruction.opcode) + " requires " +
                                            std::to_string(count) + " operands");
            }
        }

        int guestRegisterIndex(const Instruction& instruction, std::size_t index) const {
            const auto* reg = std::get_if<Register>(&operandAt(instruction, index));
            if (!reg || *reg == Register::Rc) {
                throw std::invalid_argument(opcodeName(instruction.opcode) + " operand " +
                                            std::to_string(index + 1) + " must be a general register");
            }
            const int guestIndex = static_cast<int>(*reg);
            if (guestIndex >= GuestRegisterCount) {
                throw std::invalid_argument("Invalid SimpleASM general register");
            }
            return guestIndex;
        }

        static int64_t immediate(const Instruction& instruction, std::size_t index) {
            const auto* value = std::get_if<Immediate>(&operandAt(instruction, index));
            if (!value || value->type == Type::Text) {
                throw std::invalid_argument(opcodeName(instruction.opcode) + " operand " +
                                            std::to_string(index + 1) + " must be a numeric immediate");
            }
            return value->numericalValue;
        }

        static int nativeRegister(int guestIndex) {
            // Avoid RSP and syscall-clobbered R11; RAX, RCX, RDX, RSI, and RDI
            // are reserved for emitted operations. The mapped registers survive
            // Linux syscalls used by WRTE.
            static constexpr int mapping[DirectGuestRegisterCount] = {
                8, 9, 10, 12, 13, 14, 15, 3, 5
            };
            if (guestIndex < 0 || guestIndex >= DirectGuestRegisterCount) {
                throw std::invalid_argument("SimpleASM register is not directly mapped to x86");
            }
            return mapping[guestIndex];
        }

        const Address& address(const Instruction& instruction, std::size_t index) const {
            const auto* value = std::get_if<Address>(&operandAt(instruction, index));
            if (!value || (!value->label && !value->baseRegister)) {
                throw std::invalid_argument(opcodeName(instruction.opcode) + " operand " +
                                            std::to_string(index + 1) + " must be an address");
            }
            if (value->label && dataLabels_.find(*value->label) == dataLabels_.end()) {
                throw std::invalid_argument("Unknown data label in address: " + *value->label);
            }
            if (value->baseRegister) {
                const int reg = static_cast<int>(*value->baseRegister);
                if (reg >= GuestRegisterCount) {
                    throw std::invalid_argument("Invalid SimpleASM address base register");
                }
            }
            return *value;
        }

        static int registerCodeForGuest(Register reg) {
            if (reg == Register::Rc || static_cast<int>(reg) >= DirectGuestRegisterCount) {
                throw std::invalid_argument("SimpleASM register is not directly mapped to x86");
            }
            return nativeRegister(static_cast<int>(reg));
        }

        static void emitRex(std::vector<uint8_t>& output, bool wide, int reg, int index, int rm,
                            bool force = false) {
            const uint8_t rex = static_cast<uint8_t>(0x40 | (wide ? 0x08 : 0) |
                ((reg >> 3) << 2) | ((index >> 3) << 1) | (rm >> 3));
            if (rex != 0x40 || force) {
                append8(output, rex);
            }
        }

        std::size_t spillOffset(int guestIndex) const {
            if (guestIndex < DirectGuestRegisterCount || guestIndex >= GuestRegisterCount) {
                throw std::logic_error("Invalid spilled SimpleASM register");
            }
            return programDataSize_ + static_cast<std::size_t>(guestIndex - DirectGuestRegisterCount) * 8;
        }

        void emitSpillInstruction(uint8_t opcode, int regField, int guestIndex, bool wide = true) {
            emitRex(code_, wide, regField, 0, 0);
            append8(code_, opcode);
            append8(code_, static_cast<uint8_t>(((regField & 7) << 3) | 5));
            const std::size_t fieldOffset = code_.size();
            append32(code_, 0);
            ripFixups_.push_back({fieldOffset, static_cast<int64_t>(spillOffset(guestIndex)), code_.size()});
        }

        void emitLoadGuestRegister(int guestIndex, int nativeDestination) {
            if (guestIndex < DirectGuestRegisterCount) {
                const int source = nativeRegister(guestIndex);
                if (source != nativeDestination) {
                    emitRegReg(0x89, source, nativeDestination);
                }
            } else {
                emitSpillInstruction(0x8B, nativeDestination, guestIndex);
            }
        }

        void emitStoreGuestRegister(int guestIndex, int nativeSource) {
            if (guestIndex < DirectGuestRegisterCount) {
                const int destination = nativeRegister(guestIndex);
                if (destination != nativeSource) {
                    emitRegReg(0x89, nativeSource, destination);
                }
            } else {
                emitSpillInstruction(0x89, nativeSource, guestIndex);
            }
        }

        void emitAddressModRM(int regField, const Address& value, int64_t extraDisplacement = 0,
                              int baseOverride = -1) {
            if ((extraDisplacement > 0 && value.displacement > INT64_MAX - extraDisplacement) ||
                (extraDisplacement < 0 && value.displacement < INT64_MIN - extraDisplacement)) {
                throw std::invalid_argument("Address displacement overflow");
            }
            const int64_t displacement = value.displacement + extraDisplacement;
            if (value.label) {
                append8(code_, static_cast<uint8_t>(((regField & 7) << 3) | 5));
                append32(code_, 0);
                const int64_t labelOffset = static_cast<int64_t>(dataLabels_.at(*value.label));
                if ((displacement > 0 && labelOffset > INT64_MAX - displacement) ||
                    (displacement < 0 && labelOffset < INT64_MIN - displacement)) {
                    throw std::invalid_argument("Data-label displacement overflow");
                }
                ripFixups_.push_back({code_.size() - 4, labelOffset + displacement, code_.size()});
                return;
            }

            const int base = baseOverride >= 0 ? baseOverride :
                registerCodeForGuest(*value.baseRegister);
            signed32Bits(displacement, "Address displacement");
            append8(code_, static_cast<uint8_t>(0x80 | ((regField & 7) << 3) | (base & 7)));
            if ((base & 7) == 4) {
                append8(code_, 0x24); // SIB: no index, base register.
            }
            append32(code_, static_cast<uint32_t>(static_cast<int32_t>(displacement)));
        }

        void emitRegReg(uint8_t opcode, int regField, int rmField, bool wide = true,
                        bool forceRex = false) {
            emitRex(code_, wide, regField, 0, rmField, forceRex);
            append8(code_, opcode);
            append8(code_, static_cast<uint8_t>(0xC0 | ((regField & 7) << 3) | (rmField & 7)));
        }

        void emitMemInstruction(const std::vector<uint8_t>& opcode, int regField, const Address& value,
                                bool wide, bool forceRex = false) {
            int baseOverride = -1;
            if (!value.label && static_cast<int>(*value.baseRegister) >= DirectGuestRegisterCount) {
                emitLoadGuestRegister(static_cast<int>(*value.baseRegister), SpillAddressRegister);
                baseOverride = SpillAddressRegister;
            }
            const int base = value.label ? 0 : (baseOverride >= 0 ? baseOverride :
                registerCodeForGuest(*value.baseRegister));
            emitRex(code_, wide, regField, 0, base, forceRex);
            code_.insert(code_.end(), opcode.begin(), opcode.end());
            emitAddressModRM(regField, value, 0, baseOverride);
        }

        void emitNativeBaseMemInstruction(const std::vector<uint8_t>& opcode, int regField,
                                          int baseRegister, int32_t displacement, bool wide) {
            emitRex(code_, wide, regField, 0, baseRegister);
            code_.insert(code_.end(), opcode.begin(), opcode.end());
            append8(code_, static_cast<uint8_t>(0x80 | ((regField & 7) << 3) |
                                                (baseRegister & 7)));
            if ((baseRegister & 7) == 4) {
                append8(code_, 0x24);
            }
            append32(code_, static_cast<uint32_t>(displacement));
        }

        void emitRegImmediate(int reg, uint64_t value) {
            emitRex(code_, true, 0, 0, reg);
            append8(code_, static_cast<uint8_t>(0xB8 + (reg & 7)));
            append64(code_, value);
        }

        void emitGroupImmediateRegister(uint8_t opcode, int group, int reg, uint8_t value,
                                        bool wide = true) {
            emitRex(code_, wide, group, 0, reg);
            append8(code_, opcode);
            append8(code_, static_cast<uint8_t>(0xC0 | ((group & 7) << 3) | (reg & 7)));
            append8(code_, value);
        }

        void emitConditionStore(uint32_t value) {
            append8(code_, 0xC7);
            append8(code_, 0x05); // mov dword ptr [RIP + disp32], imm32
            const std::size_t fieldOffset = code_.size();
            append32(code_, 0);
            append32(code_, value);
            ripFixups_.push_back({fieldOffset, static_cast<int64_t>(conditionOffset_), code_.size()});
        }

        void emitConditionCompare(uint8_t value) {
            append8(code_, 0x83);
            append8(code_, 0x3D); // cmp dword ptr [RIP + disp32], imm8
            const std::size_t fieldOffset = code_.size();
            append32(code_, 0);
            append8(code_, value);
            ripFixups_.push_back({fieldOffset, static_cast<int64_t>(conditionOffset_), code_.size()});
        }

        void emitBranch(uint8_t condition, const std::string& label) {
            if (condition == 0xFF) {
                append8(code_, 0xE9);
            } else {
                append8(code_, 0x0F);
                append8(code_, static_cast<uint8_t>(0x80 | condition));
            }
            const std::size_t field = code_.size();
            append32(code_, 0);
            branchFixups_.push_back({field, label});
        }

        std::size_t emitConditionalPlaceholder(uint8_t condition) {
            append8(code_, 0x0F);
            append8(code_, static_cast<uint8_t>(0x80 | condition));
            const std::size_t field = code_.size();
            append32(code_, 0);
            return field;
        }

        void patchLocalBranch(std::size_t field, std::size_t target, const std::string& context) {
            patch32(code_, field, signed32Bits(static_cast<int64_t>(target) -
                static_cast<int64_t>(field + 4), context));
        }

        void emitLocalBranch(uint8_t condition, std::size_t targetOffset) {
            if (condition == 0xFF) {
                append8(code_, 0xE9);
            } else {
                append8(code_, 0x0F);
                append8(code_, static_cast<uint8_t>(0x80 | condition));
            }
            const std::size_t field = code_.size();
            append32(code_, 0);
            patchLocalBranch(field, targetOffset, "Local x86-64 branch");
        }

        std::string branchLabel(const Instruction& instruction, std::size_t index) const {
            const Operand& operand = operandAt(instruction, index);
            std::string label;
            if (const auto* value = std::get_if<Address>(&operand); value && value->label) {
                label = *value->label;
            } else if (const auto* text = std::get_if<std::string>(&operand)) {
                label = *text;
            } else {
                throw std::invalid_argument(opcodeName(instruction.opcode) + " operand " +
                                            std::to_string(index + 1) + " must be a code label");
            }
            if (codeLabels_.find(label) == codeLabels_.end()) {
                // Forward labels are validated after all code labels are collected.
                const bool exists = std::any_of(program_.codeSection.begin(), program_.codeSection.end(),
                    [&](const Instruction& candidate) {
                        return candidate.label && *candidate.label == label;
                    });
                if (!exists) {
                    throw std::invalid_argument("Unknown code label: " + label);
                }
            }
            return label;
        }

        uint8_t branchCondition(const Instruction& instruction, std::size_t index) const {
            const Operand& operand = operandAt(instruction, index);
            int64_t value = -1;
            if (const auto* text = std::get_if<std::string>(&operand)) {
                if (text->size() != 2 ||
                    !std::all_of(text->begin(), text->end(), [](char ch) { return ch == '0' || ch == '1'; })) {
                    throw std::invalid_argument("BRC condition must be a 2-bit condition code");
                }
                value = ((*text)[0] - '0') * 2 + ((*text)[1] - '0');
            } else if (const auto* imm = std::get_if<Immediate>(&operand);
                       imm && imm->type != Type::Text) {
                value = imm->numericalValue;
            }
            if (value < 0 || value > 3) {
                throw std::invalid_argument("BRC condition must be between 0 and 3");
            }
            return static_cast<uint8_t>(value);
        }

        void emitStore(const Instruction& instruction) {
            const int sourceRegister = guestRegisterIndex(instruction, 0);
            const Address& destination = address(instruction, 1);
            const int64_t size = immediate(instruction, 2);
            if (size < 1 || size > 8) {
                throw std::invalid_argument("ST size must be between 1 and 8 bytes");
            }
            emitMemInstruction({0x8D}, 6, destination, true); // lea rsi, [destination]
            emitBoundsCheck(static_cast<uint64_t>(size));
            emitLoadGuestRegister(sourceRegister, 0); // Preserve the guest value in RAX.
            for (int64_t byte = 0; byte < size; ++byte) {
                // mov byte ptr [rsi + byte], al
                emitNativeBaseMemInstruction({0x88}, 0, 6, static_cast<int32_t>(byte), false);
                if (byte + 1 < size) {
                    emitGroupImmediateRegister(0xC1, 5, 0, 8);
                }
            }
        }

        // Expects the effective address in RSI. Jumps to the shared bounds trap
        // unless [RSI, RSI + size) lies inside program storage, so that no
        // access reaches the register spill slots or condition state placed
        // after storage. Clobbers RDI and RDX; leaves RDX holding the storage
        // offset of RSI when the access is in bounds.
        void emitBoundsCheck(uint64_t size) {
            if (size > programDataSize_) {
                append8(code_, 0xE9); // jmp bounds trap
                boundsTrapFixups_.push_back(code_.size());
                append32(code_, 0);
                return;
            }
            emitRipRelativeAddress(7, 0);   // lea rdi, [program storage]
            emitRegReg(0x89, 6, 2);         // mov rdx, rsi
            emitRegReg(0x29, 7, 2);         // sub rdx, rdi
            emitRegImmediate(7, programDataSize_ - size); // mov rdi, last valid offset
            emitRegReg(0x39, 7, 2);         // cmp rdx, rdi
            boundsTrapFixups_.push_back(emitConditionalPlaceholder(0x07)); // ja bounds trap
        }

        void emitBoundsTrap() {
            if (boundsTrapFixups_.empty()) {
                return;
            }
            const std::size_t trap = code_.size();
            for (const std::size_t field : boundsTrapFixups_) {
                patchLocalBranch(field, trap, "Bounds trap branch");
            }
            append8(code_, 0xBF);
            append32(code_, 2); // stderr
            emitRipRelativeAddress(6, boundsMessageOffset_);
            append8(code_, 0xBA);
            append32(code_, static_cast<uint32_t>(NativeBoundsMessageLength));
            append8(code_, 0xB8);
            append32(code_, 1); // write syscall
            append8(code_, 0x0F);
            append8(code_, 0x05);
            append8(code_, 0xBF);
            append32(code_, 1); // exit status
            append8(code_, 0xB8);
            append32(code_, 60); // exit syscall
            append8(code_, 0x0F);
            append8(code_, 0x05);
        }

        void emitTextWrite(const Instruction& instruction) {
            const Address& source = address(instruction, 0);
            emitMemInstruction({0x8D}, 6, source, true); // lea rsi, [source]
            emitBoundsCheck(1);
            // Scan for the terminator, but never past the end of storage.
            emitRegImmediate(1, programDataSize_); // mov rcx, storage size
            emitRegReg(0x29, 2, 1);                // sub rcx, rdx: bytes remaining
            append8(code_, 0x31);
            append8(code_, 0xD2); // xor edx, edx
            const std::size_t scan = code_.size();
            emitRegReg(0x39, 1, 2); // cmp rdx, rcx
            const std::size_t endOfStorageField = emitConditionalPlaceholder(0x04); // je
            append8(code_, 0x80);
            append8(code_, 0x3C);
            append8(code_, 0x16);
            append8(code_, 0x00); // cmp byte ptr [rsi + rdx], 0
            const std::size_t doneScanField = emitConditionalPlaceholder(0x04); // je
            append8(code_, 0x48);
            append8(code_, 0xFF);
            append8(code_, 0xC2); // inc rdx
            emitLocalBranch(0xFF, scan);
            const std::size_t afterScan = code_.size();
            patchLocalBranch(endOfStorageField, afterScan, "WRTE storage-end exit");
            patchLocalBranch(doneScanField, afterScan, "WRTE scan exit");

            const std::size_t writeLoop = code_.size();
            append8(code_, 0xB8);
            append32(code_, 1); // write syscall
            append8(code_, 0xBF);
            append32(code_, 1); // stdout
            append8(code_, 0x0F);
            append8(code_, 0x05); // syscall
            append8(code_, 0x48);
            append8(code_, 0x85);
            append8(code_, 0xC0); // test rax, rax
            const std::size_t zeroWriteField = emitConditionalPlaceholder(0x04); // je done
            const std::size_t errorBranchField = emitConditionalPlaceholder(0x08); // js error
            append8(code_, 0x48);
            append8(code_, 0x01);
            append8(code_, 0xC6); // add rsi, rax
            append8(code_, 0x48);
            append8(code_, 0x29);
            append8(code_, 0xC2); // sub rdx, rax
            const std::size_t moreBytesField = emitConditionalPlaceholder(0x05); // jne write loop
            append8(code_, 0xE9);
            const std::size_t completedField = code_.size();
            append32(code_, 0);
            const std::size_t errorHandling = code_.size();
            append8(code_, 0x48);
            append8(code_, 0x83);
            append8(code_, 0xF8);
            append8(code_, 0xFC); // cmp rax, -EINTR
            const std::size_t notInterruptedField = emitConditionalPlaceholder(0x05); // jne done
            emitLocalBranch(0xFF, writeLoop);
            const std::size_t done = code_.size();
            patchLocalBranch(zeroWriteField, done, "WRTE zero-write branch");
            patchLocalBranch(errorBranchField, errorHandling, "WRTE error branch");
            patchLocalBranch(moreBytesField, writeLoop, "WRTE partial-write branch");
            patchLocalBranch(completedField, done, "WRTE completion branch");
            patchLocalBranch(notInterruptedField, done, "WRTE error completion branch");
        }

        void emitRipRelativeAddress(int destination, std::size_t dataOffset) {
            emitRex(code_, true, destination, 0, 0);
            append8(code_, 0x8D);
            append8(code_, static_cast<uint8_t>(((destination & 7) << 3) | 5));
            const std::size_t fieldOffset = code_.size();
            append32(code_, 0);
            ripFixups_.push_back({fieldOffset, static_cast<int64_t>(dataOffset), code_.size()});
        }

        void emitWriteAll(int fd, uint64_t length) {
            if (length == 0) {
                throw std::logic_error("Cannot emit an empty state snapshot write");
            }
            const std::size_t writeLoop = code_.size();
            append8(code_, 0xB8);
            append32(code_, 1); // write syscall
            append8(code_, 0xBF);
            append32(code_, static_cast<uint32_t>(fd));
            append8(code_, 0x0F);
            append8(code_, 0x05); // syscall
            append8(code_, 0x48);
            append8(code_, 0x85);
            append8(code_, 0xC0); // test rax, rax
            const std::size_t zeroWriteField = emitConditionalPlaceholder(0x04); // je error
            const std::size_t errorBranchField = emitConditionalPlaceholder(0x08); // js error
            append8(code_, 0x48);
            append8(code_, 0x01);
            append8(code_, 0xC6); // add rsi, rax
            append8(code_, 0x48);
            append8(code_, 0x29);
            append8(code_, 0xC2); // sub rdx, rax
            const std::size_t moreBytesField = emitConditionalPlaceholder(0x05); // jne write loop
            append8(code_, 0xE9);
            const std::size_t completedField = code_.size();
            append32(code_, 0);
            const std::size_t errorHandling = code_.size();
            append8(code_, 0x48);
            append8(code_, 0x83);
            append8(code_, 0xF8);
            append8(code_, 0xFC); // cmp rax, -EINTR
            const std::size_t notInterruptedField = emitConditionalPlaceholder(0x05); // jne error
            emitLocalBranch(0xFF, writeLoop);
            const std::size_t error = code_.size();
            append8(code_, 0xBF);
            append32(code_, 255);
            append8(code_, 0xB8);
            append32(code_, 60); // exit syscall
            append8(code_, 0x0F);
            append8(code_, 0x05);
            const std::size_t done = code_.size();
            patchLocalBranch(zeroWriteField, error, "State snapshot zero-write branch");
            patchLocalBranch(errorBranchField, errorHandling, "State snapshot error branch");
            patchLocalBranch(moreBytesField, writeLoop, "State snapshot partial-write branch");
            patchLocalBranch(completedField, done, "State snapshot completion branch");
            patchLocalBranch(notInterruptedField, error, "State snapshot EINTR branch");
        }

        void emitStateSnapshot() {
            if (!stateSnapshotFd_) {
                return;
            }

            emitRipRelativeAddress(7, stateSnapshotOffset_); // lea rdi, [snapshot header]
            for (int guest = 0; guest < GuestRegisterCount; ++guest) {
                if (guest < DirectGuestRegisterCount) {
                    emitNativeBaseMemInstruction({0x89}, nativeRegister(guest), 7,
                                                 16 + guest * 8, true);
                } else {
                    emitSpillInstruction(0x8B, 0, guest);
                    emitNativeBaseMemInstruction({0x89}, 0, 7, 16 + guest * 8, true);
                }
            }

            append8(code_, 0x8B); // mov eax, dword ptr [rip + condition]
            append8(code_, 0x05);
            const std::size_t conditionFieldOffset = code_.size();
            append32(code_, 0);
            ripFixups_.push_back({
                conditionFieldOffset, static_cast<int64_t>(conditionOffset_), code_.size()
            });
            append8(code_, 0x89); // mov dword ptr [rdi + condition offset], eax
            append8(code_, 0x87);
            append32(code_, 16 + GuestRegisterCount * 8);

            emitRipRelativeAddress(6, stateSnapshotOffset_); // lea rsi, [snapshot header]
            append8(code_, 0xBA);
            append32(code_, static_cast<uint32_t>(StateSnapshotHeaderSize));
            emitWriteAll(*stateSnapshotFd_, StateSnapshotHeaderSize);

            if (programDataSize_ != 0) {
                emitRipRelativeAddress(6, 0); // lea rsi, [program storage]
                append8(code_, 0xBA);
                append32(code_, static_cast<uint32_t>(programDataSize_));
                emitWriteAll(*stateSnapshotFd_, programDataSize_);
            }
        }

        void emitExit() {
            emitStateSnapshot();
            emitRegReg(0x89, nativeRegister(0), 7); // mov rdi, R0
            append8(code_, 0xB8);
            append32(code_, 60); // Linux x86-64 exit syscall
            append8(code_, 0x0F);
            append8(code_, 0x05);
        }

        void emitInstruction(const Instruction& instruction) {
            auto binary = [&](uint8_t opcode) {
                requireOperandCount(instruction, 2);
                const int destination = guestRegisterIndex(instruction, 0);
                const int source = guestRegisterIndex(instruction, 1);
                emitLoadGuestRegister(destination, 0);
                emitLoadGuestRegister(source, 1);
                emitRegReg(opcode, 1, 0);
                emitStoreGuestRegister(destination, 0);
            };

            switch (instruction.opcode) {
                case Opcode::LI: {
                    requireOperandCount(instruction, 2);
                    const int destination = guestRegisterIndex(instruction, 0);
                    emitRegImmediate(0, static_cast<uint64_t>(immediate(instruction, 1)));
                    emitStoreGuestRegister(destination, 0);
                    break;
                }
                case Opcode::LR: {
                    requireOperandCount(instruction, 2);
                    const int destination = guestRegisterIndex(instruction, 0);
                    const int source = guestRegisterIndex(instruction, 1);
                    emitLoadGuestRegister(source, 0);
                    emitStoreGuestRegister(destination, 0);
                    break;
                }
                case Opcode::LA: {
                    requireOperandCount(instruction, 2);
                    const int destination = guestRegisterIndex(instruction, 0);
                    emitMemInstruction({0x8D}, 0, address(instruction, 1), true);
                    emitStoreGuestRegister(destination, 0);
                    break;
                }
                case Opcode::LMU:
                case Opcode::LMS: {
                    requireOperandCount(instruction, 3);
                    const int destination = guestRegisterIndex(instruction, 0);
                    const Address& source = address(instruction, 1);
                    const int64_t size = immediate(instruction, 2);
                    if (size < 1 || size > 8) {
                        throw std::invalid_argument(opcodeName(instruction.opcode) +
                                                    " size must be between 1 and 8 bytes");
                    }
                    // Resolve the address before clearing the destination; the
                    // destination may also be the address's base register.
                    emitMemInstruction({0x8D}, 6, source, true); // lea rsi, [source]
                    emitBoundsCheck(static_cast<uint64_t>(size));
                    emitRegReg(0x31, 1, 1);
                    for (int64_t byte = 0; byte < size; ++byte) {
                        emitNativeBaseMemInstruction({0x0F, 0xB6}, 0, 6,
                                                     static_cast<int32_t>(byte), true);
                        if (byte != 0) {
                            emitGroupImmediateRegister(0xC1, 4, 0, static_cast<uint8_t>(byte * 8));
                        }
                        emitRegReg(0x09, 0, 1);
                    }
                    if (instruction.opcode == Opcode::LMS && size < 8) {
                        const uint8_t shift = static_cast<uint8_t>(64 - size * 8);
                        emitGroupImmediateRegister(0xC1, 4, 1, shift);
                        emitGroupImmediateRegister(0xC1, 7, 1, shift);
                    }
                    emitStoreGuestRegister(destination, 1);
                    break;
                }
                case Opcode::ST:
                    requireOperandCount(instruction, 3);
                    emitStore(instruction);
                    break;
                case Opcode::AND: binary(0x21); break;
                case Opcode::OR: binary(0x09); break;
                case Opcode::XOR: binary(0x31); break;
                case Opcode::ADD: binary(0x01); break;
                case Opcode::SUB: binary(0x29); break;
                case Opcode::MUL:
                case Opcode::MULS: {
                    requireOperandCount(instruction, 2);
                    const int destination = guestRegisterIndex(instruction, 0);
                    const int source = guestRegisterIndex(instruction, 1);
                    emitLoadGuestRegister(destination, 0);
                    emitLoadGuestRegister(source, 1);
                    emitRex(code_, true, 0, 0, 1);
                    append8(code_, 0x0F);
                    append8(code_, 0xAF);
                    append8(code_, 0xC1); // imul rax, rcx
                    emitStoreGuestRegister(destination, 0);
                    break;
                }
                case Opcode::DIV:
                case Opcode::DIVS: {
                    requireOperandCount(instruction, 2);
                    const int destination = guestRegisterIndex(instruction, 0);
                    const int divisor = guestRegisterIndex(instruction, 1);
                    emitLoadGuestRegister(destination, 0);
                    emitLoadGuestRegister(divisor, 1);
                    if (instruction.opcode == Opcode::DIVS) {
                        // x86 IDIV traps on INT64_MIN / -1, while SimpleASM wraps
                        // the mathematically overflowing quotient back to INT64_MIN.
                        emitRegImmediate(2, UINT64_C(0x8000000000000000));
                        emitRegReg(0x39, 2, 0); // cmp rax, INT64_MIN
                        append8(code_, 0x0F);
                        append8(code_, 0x85); // jne normal division
                        const std::size_t notMinimumField = code_.size();
                        append32(code_, 0);
                        emitGroupImmediateRegister(0x83, 7, 1, 0xFF); // cmp divisor, -1
                        append8(code_, 0x0F);
                        append8(code_, 0x85); // jne normal division
                        const std::size_t notMinusOneField = code_.size();
                        append32(code_, 0);
                        // The overflow result is already in RAX.
                        append8(code_, 0xE9);
                        const std::size_t overflowDoneField = code_.size();
                        append32(code_, 0);
                        const std::size_t normalDivision = code_.size();
                        patch32(code_, notMinimumField, signed32Bits(
                            static_cast<int64_t>(normalDivision) -
                                static_cast<int64_t>(notMinimumField + 4),
                            "Signed division overflow branch"));
                        patch32(code_, notMinusOneField, signed32Bits(
                            static_cast<int64_t>(normalDivision) -
                                static_cast<int64_t>(notMinusOneField + 4),
                            "Signed division overflow branch"));
                        append8(code_, 0x48);
                        append8(code_, 0x99); // cqo
                        emitRex(code_, true, 7, 0, 1);
                        append8(code_, 0xF7);
                        append8(code_, 0xF9); // idiv rcx
                        const std::size_t divisionDone = code_.size();
                        patch32(code_, overflowDoneField, signed32Bits(
                            static_cast<int64_t>(divisionDone) -
                                static_cast<int64_t>(overflowDoneField + 4),
                            "Signed division completion"));
                    } else {
                        append8(code_, 0x48);
                        append8(code_, 0x31);
                        append8(code_, 0xD2); // xor rdx, rdx
                        emitRex(code_, true, 6, 0, 1);
                        append8(code_, 0xF7);
                        append8(code_, 0xF1); // div rcx
                    }
                    emitStoreGuestRegister(destination, 0);
                    break;
                }
                case Opcode::ADDI:
                case Opcode::SUBI: {
                    requireOperandCount(instruction, 2);
                    const int destination = guestRegisterIndex(instruction, 0);
                    emitLoadGuestRegister(destination, 1);
                    emitRegImmediate(0, static_cast<uint64_t>(immediate(instruction, 1)));
                    emitRegReg(instruction.opcode == Opcode::ADDI ? 0x01 : 0x29, 0, 1);
                    emitStoreGuestRegister(destination, 1);
                    break;
                }
                case Opcode::LSH:
                case Opcode::RSH:
                case Opcode::RSHS: {
                    requireOperandCount(instruction, 2);
                    const int destination = guestRegisterIndex(instruction, 0);
                    const int64_t shift = immediate(instruction, 1);
                    if (shift < 0 || shift > 63) {
                        throw std::invalid_argument("Shift must be between 0 and 63");
                    }
                    const int group = instruction.opcode == Opcode::LSH ? 4 :
                                      instruction.opcode == Opcode::RSH ? 5 : 7;
                    emitLoadGuestRegister(destination, 0);
                    emitGroupImmediateRegister(0xC1, group, 0,
                                               static_cast<uint8_t>(shift));
                    emitStoreGuestRegister(destination, 0);
                    break;
                }
                case Opcode::CMP:
                case Opcode::CMPS: {
                    requireOperandCount(instruction, 2);
                    const int lhs = guestRegisterIndex(instruction, 0);
                    const int rhs = guestRegisterIndex(instruction, 1);
                    emitLoadGuestRegister(lhs, 0);
                    emitLoadGuestRegister(rhs, 1);
                    emitRegReg(0x39, 1, 0); // cmp lhs, rhs
                    append8(code_, 0x0F);
                    append8(code_, 0x84); // je equal
                    const std::size_t equalField = code_.size();
                    append32(code_, 0);
                    append8(code_, 0x0F);
                    append8(code_, instruction.opcode == Opcode::CMP ? 0x82 : 0x8C);
                    const std::size_t lessField = code_.size();
                    append32(code_, 0);
                    emitConditionStore(2);
                    append8(code_, 0xE9);
                    const std::size_t doneField = code_.size();
                    append32(code_, 0);
                    const std::size_t lessOffset = code_.size();
                    emitConditionStore(1);
                    append8(code_, 0xE9);
                    const std::size_t lessDoneField = code_.size();
                    append32(code_, 0);
                    const std::size_t equalOffset = code_.size();
                    emitConditionStore(0);
                    const std::size_t doneOffset = code_.size();
                    patch32(code_, equalField, signed32Bits(
                        static_cast<int64_t>(equalOffset) - static_cast<int64_t>(equalField + 4),
                        "Comparison equal branch"));
                    patch32(code_, lessField, signed32Bits(
                        static_cast<int64_t>(lessOffset) - static_cast<int64_t>(lessField + 4),
                        "Comparison less branch"));
                    patch32(code_, doneField, signed32Bits(
                        static_cast<int64_t>(doneOffset) - static_cast<int64_t>(doneField + 4),
                        "Comparison greater branch"));
                    patch32(code_, lessDoneField, signed32Bits(
                        static_cast<int64_t>(doneOffset) - static_cast<int64_t>(lessDoneField + 4),
                        "Comparison less completion"));
                    break;
                }
                case Opcode::BRU:
                    requireOperandCount(instruction, 1);
                    emitBranch(0xFF, branchLabel(instruction, 0));
                    break;
                case Opcode::BRC: {
                    requireOperandCount(instruction, 2);
                    const uint8_t condition = branchCondition(instruction, 1);
                    emitConditionCompare(condition);
                    emitBranch(0x04, branchLabel(instruction, 0)); // je
                    break;
                }
                case Opcode::WRTE:
                    requireOperandCount(instruction, 1);
                    emitTextWrite(instruction);
                    break;
                case Opcode::EXIT:
                    requireOperandCount(instruction, 0);
                    emitExit();
                    break;
                case Opcode::DEF:
                    throw std::invalid_argument("DEF must be represented in the data section");
            }
        }

        void buildData() {
            for (const auto& entry : program_.dataSection) {
                if (!entry.label.empty()) {
                    dataLabels_[entry.label] = data_.size();
                }
                if (entry.value.type == Type::Text) {
                    for (unsigned char byte : entry.value.textValue) {
                        data_.push_back(byte);
                    }
                    data_.push_back(0);
                } else {
                    append64(data_, static_cast<uint64_t>(entry.value.numericalValue));
                }
            }
            programDataSize_ = data_.size();
            if (stateSnapshotFd_ && programDataSize_ > UINT32_MAX) {
                throw std::invalid_argument("x86 state snapshots support at most 4 GiB of program storage");
            }
            // Keep persistent backing storage for the guest registers not mapped
            // to native registers, after the program's declared data entries.
            data_.resize(data_.size() + (GuestRegisterCount - DirectGuestRegisterCount) * 8, 0);
            conditionOffset_ = data_.size();
            data_.resize(data_.size() + 8, 0);
            if (stateSnapshotFd_) {
                stateSnapshotOffset_ = data_.size();
                data_.insert(data_.end(), {'S', 'A', 'S', 'M', 'S', 'T', '3', 0});
                append64(data_, static_cast<uint64_t>(programDataSize_));
                data_.resize(data_.size() + GuestRegisterCount * 8 + 8, 0);
            }
            boundsMessageOffset_ = data_.size();
            data_.insert(data_.end(), NativeBoundsMessage,
                         NativeBoundsMessage + NativeBoundsMessageLength);
        }

        void rejectStaticallyInvalidOperations() const {
            ::rejectStaticallyInvalidOperations(
                program_, dataLabels_, data_, programDataSize_, "x86");
        }

        void buildCode() {
            // SimpleASM does not define initial register values. The emitter still
            // zeroes the directly mapped registers so that they start the same way
            // as the spilled registers, whose slots live in zero-filled data.
            for (int guest = 0; guest < DirectGuestRegisterCount; ++guest) {
                const int native = nativeRegister(guest);
                emitRegReg(0x31, native, native);
            }
            for (const auto& instruction : program_.codeSection) {
                if (instruction.label) {
                    codeLabels_[*instruction.label] = code_.size();
                }
                emitInstruction(instruction);
            }
            // Reaching the end of .CODE is equivalent to EXIT with the current R0.
            emitExit();
            emitBoundsTrap();
        }

        void resolveFixups(std::size_t dataFileOffset) {
            for (const auto& fixup : branchFixups_) {
                const auto target = codeLabels_.find(fixup.label);
                if (target == codeLabels_.end()) {
                    throw std::invalid_argument("Unknown code label: " + fixup.label);
                }
                const int64_t displacement = static_cast<int64_t>(target->second) -
                                             static_cast<int64_t>(fixup.fieldOffset + 4);
                patch32(code_, fixup.fieldOffset, signed32Bits(displacement, "Code-label branch"));
            }
            for (const auto& fixup : ripFixups_) {
                const int64_t target = static_cast<int64_t>(dataFileOffset) + fixup.targetDataOffset;
                const int64_t instructionEnd =
                    static_cast<int64_t>(CodeFileOffset + fixup.nextInstructionOffset);
                patch32(code_, fixup.fieldOffset,
                        signed32Bits(target - instructionEnd, "RIP-relative data reference"));
            }
        }

        std::vector<uint8_t> buildElf() {
            const std::size_t dataFileOffset = alignTo(CodeFileOffset + code_.size(), ElfPageSize);
            resolveFixups(dataFileOffset);
            return buildStaticElfImage(ElfMachineX86_64, ImageBase, CodeFileOffset, dataFileOffset, code_, data_);
        }

    public:
        explicit X86CodeGenerator(const Program& program, std::optional<int> stateSnapshotFd)
            : program_(program), stateSnapshotFd_(stateSnapshotFd) {}

        std::vector<uint8_t> generate() {
            buildData();
            rejectStaticallyInvalidOperations();
            buildCode();
            return buildElf();
        }
};

class X86Emitter final : public Emitter {
    private:
        std::optional<int> stateSnapshotFd_;

    public:
        explicit X86Emitter(std::optional<int> stateSnapshotFd = std::nullopt)
            : stateSnapshotFd_(stateSnapshotFd) {}

        std::vector<uint8_t> emit(const Program& program) const override {
            return X86CodeGenerator(program, stateSnapshotFd_).generate();
        }
};

class ARMCodeGenerator {
    private:
        struct AddressFixup {
            std::size_t adrpOffset;
            std::size_t addOffset;
            int64_t dataOffset;
        };
        struct BranchFixup {
            std::size_t instructionOffset;
            std::string label;
            int condition;
        };

        static constexpr int DirectGuestRegisterCount = 10;
        static constexpr int GuestRegisterCount = 16;
        static constexpr int FirstDirectRegister = 19;
        static constexpr int AddressRegister = 16;
        static constexpr int ScratchRegister = 17;
        static constexpr std::size_t CodeFileOffset = 0x1000;
        static constexpr uint64_t ImageBase = 0x400000;
        static constexpr std::size_t SnapshotHeaderSize = 16 + GuestRegisterCount * 8 + 8;

        const Program& program_;
        std::optional<int> stateSnapshotFd_;
        std::vector<uint8_t> code_;
        std::vector<uint8_t> data_;
        std::map<std::string, std::size_t> dataLabels_;
        std::map<std::string, std::size_t> codeLabels_;
        std::vector<AddressFixup> addressFixups_;
        std::vector<BranchFixup> branchFixups_;
        std::vector<std::size_t> boundsTrapBranches_;
        std::size_t programDataSize_ = 0;
        std::size_t conditionOffset_ = 0;
        std::size_t snapshotOffset_ = 0;
        std::size_t boundsMessageOffset_ = 0;

        static const Operand& operandAt(const Instruction& instruction, std::size_t index) {
            if (index >= instruction.operands.size()) {
                throw std::invalid_argument(opcodeName(instruction.opcode) + " has too few operands");
            }
            return instruction.operands[index];
        }

        static void requireOperandCount(const Instruction& instruction, std::size_t count) {
            if (instruction.operands.size() != count) {
                throw std::invalid_argument(opcodeName(instruction.opcode) + " requires " +
                                            std::to_string(count) + " operands");
            }
        }

        int guestRegisterIndex(const Instruction& instruction, std::size_t index) const {
            const auto* reg = std::get_if<Register>(&operandAt(instruction, index));
            if (!reg || *reg == Register::Rc) {
                throw std::invalid_argument(opcodeName(instruction.opcode) + " operand " +
                                            std::to_string(index + 1) + " must be a general register");
            }
            const int guestIndex = static_cast<int>(*reg);
            if (guestIndex < 0 || guestIndex >= GuestRegisterCount) {
                throw std::invalid_argument("Invalid SimpleASM general register");
            }
            return guestIndex;
        }

        static int64_t immediate(const Instruction& instruction, std::size_t index) {
            const auto* value = std::get_if<Immediate>(&operandAt(instruction, index));
            if (!value || value->type == Type::Text) {
                throw std::invalid_argument(opcodeName(instruction.opcode) + " operand " +
                                            std::to_string(index + 1) + " must be a numeric immediate");
            }
            return value->numericalValue;
        }

        const Address& address(const Instruction& instruction, std::size_t index) const {
            const auto* value = std::get_if<Address>(&operandAt(instruction, index));
            if (!value || (!value->label && !value->baseRegister)) {
                throw std::invalid_argument(opcodeName(instruction.opcode) + " operand " +
                                            std::to_string(index + 1) + " must be an address");
            }
            if (value->label && dataLabels_.find(*value->label) == dataLabels_.end()) {
                throw std::invalid_argument("Unknown data label in address: " + *value->label);
            }
            if (value->baseRegister &&
                static_cast<int>(*value->baseRegister) >= GuestRegisterCount) {
                throw std::invalid_argument("Invalid SimpleASM address base register");
            }
            return *value;
        }

        static int nativeRegister(int guestIndex) {
            if (guestIndex < 0 || guestIndex >= DirectGuestRegisterCount) {
                throw std::logic_error("Invalid directly mapped SimpleASM register");
            }
            return FirstDirectRegister + guestIndex;
        }

        static uint32_t threeRegister(uint32_t opcode, int destination, int left, int right) {
            return opcode | (static_cast<uint32_t>(right) << 16) |
                   (static_cast<uint32_t>(left) << 5) |
                   static_cast<uint32_t>(destination);
        }

        static uint32_t addImmediate(int destination, int base, uint16_t value,
                                     bool subtract = false) {
            return (subtract ? 0xD1000000U : 0x91000000U) |
                   (static_cast<uint32_t>(value) << 10) |
                   (static_cast<uint32_t>(base) << 5) |
                   static_cast<uint32_t>(destination);
        }

        void emit(uint32_t instruction) {
            append32(code_, instruction);
        }

        static uint32_t moveWide(int destination, uint16_t value, int shift, bool keep) {
            return (keep ? 0xF2800000U : 0xD2800000U) |
                   (static_cast<uint32_t>(shift / 16) << 21) |
                   (static_cast<uint32_t>(value) << 5) |
                   static_cast<uint32_t>(destination);
        }

        void emitLoadImmediate(int destination, uint64_t value) {
            bool emitted = false;
            for (int shift = 0; shift < 64; shift += 16) {
                const uint16_t part = static_cast<uint16_t>(value >> shift);
                if (part != 0 || !emitted) {
                    emit(moveWide(destination, part, shift, emitted));
                    emitted = true;
                }
            }
        }

        void emitMove(int destination, int source) {
            emit(threeRegister(0xAA0003E0U, destination, 31, source));
        }

        void emitAdd(int destination, int left, int right) {
            emit(threeRegister(0x8B000000U, destination, left, right));
        }

        void emitSubtract(int destination, int left, int right) {
            emit(threeRegister(0xCB000000U, destination, left, right));
        }

        void emitCompare(int left, int right) {
            emit(threeRegister(0xEB00001FU, 31, left, right));
        }

        void emitCompareZero(int reg) {
            emitCompare(reg, 31);
        }

        void emitCompareWordImmediateZero(int reg) {
            emit(0x7100001FU | (static_cast<uint32_t>(reg) << 5));
        }

        std::size_t spillOffset(int guestIndex) const {
            if (guestIndex < DirectGuestRegisterCount || guestIndex >= GuestRegisterCount) {
                throw std::logic_error("Invalid spilled SimpleASM register");
            }
            return programDataSize_ + static_cast<std::size_t>(
                guestIndex - DirectGuestRegisterCount) * 8;
        }

        void emitDataAddress(int destination, int64_t dataOffset) {
            const std::size_t adrpOffset = code_.size();
            emit(0x90000000U | static_cast<uint32_t>(destination));
            const std::size_t addOffset = code_.size();
            emit(addImmediate(destination, destination, 0));
            addressFixups_.push_back({adrpOffset, addOffset, dataOffset});
        }

        void emitLoadGuestRegister(int guestIndex, int nativeDestination) {
            if (guestIndex < DirectGuestRegisterCount) {
                emitMove(nativeDestination, nativeRegister(guestIndex));
                return;
            }
            emitDataAddress(ScratchRegister, static_cast<int64_t>(spillOffset(guestIndex)));
            emit(0xF9400000U | (static_cast<uint32_t>(ScratchRegister) << 5) |
                 static_cast<uint32_t>(nativeDestination));
        }

        void emitStoreGuestRegister(int guestIndex, int nativeSource) {
            if (guestIndex < DirectGuestRegisterCount) {
                emitMove(nativeRegister(guestIndex), nativeSource);
                return;
            }
            emitDataAddress(ScratchRegister, static_cast<int64_t>(spillOffset(guestIndex)));
            emit(0xF9000000U | (static_cast<uint32_t>(ScratchRegister) << 5) |
                 static_cast<uint32_t>(nativeSource));
        }

        void emitLoadCondition(int destination) {
            emitDataAddress(ScratchRegister, static_cast<int64_t>(conditionOffset_));
            emit(0xF9400000U | (static_cast<uint32_t>(ScratchRegister) << 5) |
                 static_cast<uint32_t>(destination));
        }

        void emitStoreCondition(int source) {
            emitDataAddress(ScratchRegister, static_cast<int64_t>(conditionOffset_));
            emit(0xF9000000U | (static_cast<uint32_t>(ScratchRegister) << 5) |
                 static_cast<uint32_t>(source));
        }

        void emitAddress(const Address& value, int destination) {
            if (value.label) {
                const auto label = dataLabels_.find(*value.label);
                if (label == dataLabels_.end()) {
                    throw std::invalid_argument("Unknown data label in address: " + *value.label);
                }
                if (label->second > static_cast<std::size_t>(INT64_MAX)) {
                    throw std::invalid_argument("Data-label displacement overflow");
                }
                const int64_t labelOffset = static_cast<int64_t>(label->second);
                if (value.displacement > 0 &&
                    labelOffset > INT64_MAX - value.displacement) {
                    throw std::invalid_argument("Data-label displacement overflow");
                }
                const int64_t offset = labelOffset + value.displacement;
                emitDataAddress(destination, offset);
                return;
            }

            const int base = static_cast<int>(*value.baseRegister);
            emitLoadGuestRegister(base, ScratchRegister);
            if (value.displacement == 0) {
                emitMove(destination, ScratchRegister);
            } else {
                const uint64_t magnitude = value.displacement < 0
                    ? static_cast<uint64_t>(-(value.displacement + 1)) + 1
                    : static_cast<uint64_t>(value.displacement);
                emitLoadImmediate(9, magnitude);
                emit(threeRegister(value.displacement < 0 ? 0xCB000000U : 0x8B000000U,
                                   destination, ScratchRegister, 9));
            }
        }

        void emitLoadByte(int destination, int base, uint16_t offset) {
            emit(0x39400000U | (static_cast<uint32_t>(offset) << 10) |
                 (static_cast<uint32_t>(base) << 5) |
                 static_cast<uint32_t>(destination));
        }

        void emitStoreByte(int source, int base, uint16_t offset) {
            emit(0x39000000U | (static_cast<uint32_t>(offset) << 10) |
                 (static_cast<uint32_t>(base) << 5) |
                 static_cast<uint32_t>(source));
        }

        void emitBranch(int condition, const std::string& label) {
            const std::size_t offset = code_.size();
            emit(condition < 0 ? 0x14000000U : 0x54000000U |
                 static_cast<uint32_t>(condition));
            branchFixups_.push_back({offset, label, condition});
        }

        static uint32_t branchInstruction(std::size_t instructionOffset,
                                          std::size_t targetOffset, int condition) {
            const int64_t byteDelta = static_cast<int64_t>(targetOffset) -
                                      static_cast<int64_t>(instructionOffset);
            if ((byteDelta & 3) != 0) {
                throw std::logic_error("ARM branch target is not instruction-aligned");
            }
            const int64_t wordDelta = byteDelta / 4;
            if (condition < 0) {
                if (wordDelta < -(INT64_C(1) << 25) ||
                    wordDelta >= (INT64_C(1) << 25)) {
                    throw std::invalid_argument("ARM code-label branch is out of range");
                }
                return 0x14000000U | (static_cast<uint32_t>(wordDelta) & 0x03FFFFFFU);
            }
            if (wordDelta < -(INT64_C(1) << 18) ||
                wordDelta >= (INT64_C(1) << 18)) {
                throw std::invalid_argument("ARM conditional branch is out of range");
            }
            return 0x54000000U |
                   ((static_cast<uint32_t>(wordDelta) & 0x7FFFFU) << 5) |
                   static_cast<uint32_t>(condition);
        }

        void patchLocalBranch(std::size_t instructionOffset, std::size_t targetOffset,
                              int condition, const std::string&) {
            const uint32_t value = branchInstruction(instructionOffset, targetOffset, condition);
            for (unsigned int shift = 0; shift < 32; shift += 8) {
                code_[instructionOffset + shift / 8] = static_cast<uint8_t>(value >> shift);
            }
        }

        std::size_t emitLocalBranchPlaceholder(int condition) {
            const std::size_t offset = code_.size();
            emit(condition < 0 ? 0x14000000U : 0x54000000U |
                 static_cast<uint32_t>(condition));
            return offset;
        }

        std::string branchLabel(const Instruction& instruction, std::size_t index) const {
            const Operand& operand = operandAt(instruction, index);
            std::string label;
            if (const auto* value = std::get_if<Address>(&operand); value && value->label) {
                label = *value->label;
            } else if (const auto* text = std::get_if<std::string>(&operand)) {
                label = *text;
            } else {
                throw std::invalid_argument(opcodeName(instruction.opcode) + " operand " +
                                            std::to_string(index + 1) + " must be a code label");
            }
            const bool exists = std::any_of(program_.codeSection.begin(), program_.codeSection.end(),
                [&](const Instruction& candidate) {
                    return candidate.label && *candidate.label == label;
                });
            if (!exists) {
                throw std::invalid_argument("Unknown code label: " + label);
            }
            return label;
        }

        uint8_t branchCondition(const Instruction& instruction, std::size_t index) const {
            const Operand& operand = operandAt(instruction, index);
            int64_t value = -1;
            if (const auto* text = std::get_if<std::string>(&operand)) {
                if (text->size() == 2 &&
                    std::all_of(text->begin(), text->end(), [](char ch) {
                        return ch == '0' || ch == '1';
                    })) {
                    value = ((*text)[0] - '0') * 2 + ((*text)[1] - '0');
                } else if (text->size() == 1 && (*text == "0" || *text == "1")) {
                    value = (*text)[0] - '0';
                }
            } else if (const auto* imm = std::get_if<Immediate>(&operand);
                       imm && imm->type != Type::Text) {
                value = imm->numericalValue;
            }
            if (value < 0 || value > 3) {
                throw std::invalid_argument("BRC condition must be between 0 and 3");
            }
            return static_cast<uint8_t>(value);
        }

        void emitStore(const Instruction& instruction) {
            const int sourceRegister = guestRegisterIndex(instruction, 0);
            const Address& destination = address(instruction, 1);
            const int64_t size = immediate(instruction, 2);
            if (size < 1 || size > 8) {
                throw std::invalid_argument("ST size must be between 1 and 8 bytes");
            }

            emitAddress(destination, AddressRegister);
            emitBoundsCheck(static_cast<uint64_t>(size));
            emitLoadGuestRegister(sourceRegister, 9);
            for (int64_t byte = 0; byte < size; ++byte) {
                emitStoreByte(9, AddressRegister, static_cast<uint16_t>(byte));
                if (byte + 1 < size) {
                    emit(0xD348FC00U | (9U << 5) | 9U); // lsr x9, x9, #8
                }
            }
        }

        // Expects the effective address in X16. Branches to the shared bounds
        // trap unless [X16, X16 + size) lies inside program storage, so that no
        // access reaches the register spill slots or condition state placed
        // after storage. Clobbers X13 and X17; leaves X12 holding the storage
        // offset of X16 when the access is in bounds.
        void emitBoundsCheck(uint64_t size) {
            if (size > programDataSize_) {
                boundsTrapBranches_.push_back(emitLocalBranchPlaceholder(-1)); // b bounds trap
                return;
            }
            emitDataAddress(ScratchRegister, 0);              // x17 = program storage
            emitSubtract(12, AddressRegister, ScratchRegister); // x12 = storage offset
            emitLoadImmediate(13, programDataSize_ - size);   // x13 = last valid offset
            emitCompare(12, 13);
            emit(0x54000000U | (2U << 5) | 9U);               // b.ls past the trap branch
            boundsTrapBranches_.push_back(emitLocalBranchPlaceholder(-1)); // b bounds trap
        }

        void emitBoundsTrap() {
            if (boundsTrapBranches_.empty()) {
                return;
            }
            const std::size_t trap = code_.size();
            for (const std::size_t branch : boundsTrapBranches_) {
                patchLocalBranch(branch, trap, -1, "ARM bounds trap branch");
            }
            emitLoadImmediate(0, 2); // stderr
            emitDataAddress(1, static_cast<int64_t>(boundsMessageOffset_));
            emitLoadImmediate(2, NativeBoundsMessageLength);
            emitLoadImmediate(8, 64); // Linux AArch64 write
            emit(0xD4000001U);
            emitLoadImmediate(0, 1); // exit status
            emitLoadImmediate(8, 93); // Linux AArch64 exit
            emit(0xD4000001U);
        }

        void emitTextWrite(const Instruction& instruction) {
            emitAddress(address(instruction, 0), AddressRegister);
            emitBoundsCheck(1);
            // Scan for the terminator, but never past the end of storage.
            emitLoadImmediate(13, programDataSize_);
            emitSubtract(13, 13, 12); // x13 = bytes remaining in storage
            emitMove(9, AddressRegister);
            emitMove(10, AddressRegister);
            emitLoadImmediate(11, 0);

            const std::size_t scanLoop = code_.size();
            emitCompare(11, 13);
            const std::size_t storageEnd = emitLocalBranchPlaceholder(0);
            emitLoadByte(12, 10, 0);
            emitCompareWordImmediateZero(12);
            const std::size_t scanDone = emitLocalBranchPlaceholder(0);
            emit(addImmediate(10, 10, 1));
            emit(addImmediate(11, 11, 1));
            const std::size_t scanAgain = emitLocalBranchPlaceholder(-1);
            patchLocalBranch(scanAgain, scanLoop, -1, "ARM WRTE scan loop");

            const std::size_t writeLoop = code_.size();
            emitLoadImmediate(0, 1);
            emitMove(1, 9);
            emitMove(2, 11);
            emitLoadImmediate(8, 64);
            emit(0xD4000001U); // svc #0, Linux write
            emitCompareZero(0);
            const std::size_t zeroWrite = emitLocalBranchPlaceholder(0);
            const std::size_t errorBranch = emitLocalBranchPlaceholder(11);
            emitAdd(9, 9, 0);
            emitSubtract(11, 11, 0);
            emitCompareZero(11);
            const std::size_t moreBytes = emitLocalBranchPlaceholder(1);
            const std::size_t completed = emitLocalBranchPlaceholder(-1);
            const std::size_t errorHandling = code_.size();
            emitLoadImmediate(10, static_cast<uint64_t>(-4));
            emitCompare(0, 10);
            const std::size_t notInterrupted = emitLocalBranchPlaceholder(1);
            const std::size_t retry = emitLocalBranchPlaceholder(-1);
            const std::size_t done = code_.size();
            patchLocalBranch(storageEnd, writeLoop, 0, "ARM WRTE storage-end exit");
            patchLocalBranch(scanDone, writeLoop, 0, "ARM WRTE scan exit");
            patchLocalBranch(zeroWrite, done, 0, "ARM WRTE zero-write branch");
            patchLocalBranch(errorBranch, errorHandling, 11, "ARM WRTE error branch");
            patchLocalBranch(moreBytes, writeLoop, 1, "ARM WRTE partial-write branch");
            patchLocalBranch(completed, done, -1, "ARM WRTE completion branch");
            patchLocalBranch(notInterrupted, done, 1, "ARM WRTE EINTR branch");
            patchLocalBranch(retry, writeLoop, -1, "ARM WRTE retry branch");
            (void)scanLoop;
        }

        void emitStateWrite(int fd, uint64_t length) {
            if (length == 0) {
                throw std::logic_error("Cannot emit an empty state snapshot write");
            }
            emitLoadImmediate(10, length);
            const std::size_t writeLoop = code_.size();
            emitLoadImmediate(0, static_cast<uint64_t>(fd));
            emitMove(1, 9);
            emitMove(2, 10);
            emitLoadImmediate(8, 64);
            emit(0xD4000001U);
            emitCompareZero(0);
            const std::size_t zeroWrite = emitLocalBranchPlaceholder(0);
            const std::size_t errorBranch = emitLocalBranchPlaceholder(11);
            emitAdd(9, 9, 0);
            emitSubtract(10, 10, 0);
            emitCompareZero(10);
            const std::size_t moreBytes = emitLocalBranchPlaceholder(1);
            const std::size_t completed = emitLocalBranchPlaceholder(-1);
            const std::size_t errorHandling = code_.size();
            emitLoadImmediate(11, static_cast<uint64_t>(-4));
            emitCompare(0, 11);
            const std::size_t notInterrupted = emitLocalBranchPlaceholder(1);
            const std::size_t retry = emitLocalBranchPlaceholder(-1);
            const std::size_t error = code_.size();
            emitLoadImmediate(0, 255);
            emitLoadImmediate(8, 93);
            emit(0xD4000001U);
            const std::size_t done = code_.size();
            patchLocalBranch(zeroWrite, error, 0, "ARM snapshot zero-write branch");
            patchLocalBranch(errorBranch, errorHandling, 11, "ARM snapshot error branch");
            patchLocalBranch(moreBytes, writeLoop, 1, "ARM snapshot partial-write branch");
            patchLocalBranch(completed, done, -1, "ARM snapshot completion branch");
            patchLocalBranch(notInterrupted, error, 1, "ARM snapshot EINTR branch");
            patchLocalBranch(retry, writeLoop, -1, "ARM snapshot retry branch");
        }

        void emitStateSnapshot() {
            if (!stateSnapshotFd_) {
                return;
            }

            emitDataAddress(16, static_cast<int64_t>(snapshotOffset_));
            for (int guest = 0; guest < GuestRegisterCount; ++guest) {
                int source = 9;
                if (guest < DirectGuestRegisterCount) {
                    source = nativeRegister(guest);
                } else {
                    emitLoadGuestRegister(guest, source);
                }
                const uint16_t offset = static_cast<uint16_t>(16 + guest * 8);
                emit(0xF9000000U | (static_cast<uint32_t>(offset / 8) << 10) |
                     (16U << 5) | static_cast<uint32_t>(source));
            }
            emitLoadCondition(9);
            emit(0xF9000000U |
                 (static_cast<uint32_t>((16 + GuestRegisterCount * 8) / 8) << 10) |
                 (16U << 5) | 9U);

            emitDataAddress(9, static_cast<int64_t>(snapshotOffset_));
            emitStateWrite(*stateSnapshotFd_, SnapshotHeaderSize);
            if (programDataSize_ != 0) {
                emitDataAddress(9, 0);
                emitStateWrite(*stateSnapshotFd_, programDataSize_);
            }
        }

        void emitExit() {
            emitStateSnapshot();
            emitMove(0, nativeRegister(0));
            emitLoadImmediate(8, 93); // Linux AArch64 exit
            emit(0xD4000001U);
        }

        void emitInstruction(const Instruction& instruction) {
            auto binary = [&](uint32_t opcode) {
                requireOperandCount(instruction, 2);
                const int destination = guestRegisterIndex(instruction, 0);
                const int source = guestRegisterIndex(instruction, 1);
                emitLoadGuestRegister(destination, 9);
                emitLoadGuestRegister(source, 10);
                emit(threeRegister(opcode, 9, 9, 10));
                emitStoreGuestRegister(destination, 9);
            };

            switch (instruction.opcode) {
                case Opcode::LI: {
                    requireOperandCount(instruction, 2);
                    const int destination = guestRegisterIndex(instruction, 0);
                    emitLoadImmediate(9, static_cast<uint64_t>(immediate(instruction, 1)));
                    emitStoreGuestRegister(destination, 9);
                    break;
                }
                case Opcode::LR: {
                    requireOperandCount(instruction, 2);
                    const int destination = guestRegisterIndex(instruction, 0);
                    const int source = guestRegisterIndex(instruction, 1);
                    emitLoadGuestRegister(source, 9);
                    emitStoreGuestRegister(destination, 9);
                    break;
                }
                case Opcode::LA: {
                    requireOperandCount(instruction, 2);
                    const int destination = guestRegisterIndex(instruction, 0);
                    emitAddress(address(instruction, 1), 9);
                    emitStoreGuestRegister(destination, 9);
                    break;
                }
                case Opcode::LMU:
                case Opcode::LMS: {
                    requireOperandCount(instruction, 3);
                    const int destination = guestRegisterIndex(instruction, 0);
                    const Address& source = address(instruction, 1);
                    const int64_t size = immediate(instruction, 2);
                    if (size < 1 || size > 8) {
                        throw std::invalid_argument(opcodeName(instruction.opcode) +
                                                    " size must be between 1 and 8 bytes");
                    }
                    emitAddress(source, AddressRegister);
                    emitBoundsCheck(static_cast<uint64_t>(size));
                    emitLoadImmediate(9, 0);
                    for (int64_t byte = 0; byte < size; ++byte) {
                        emitLoadByte(10, AddressRegister, static_cast<uint16_t>(byte));
                        if (byte != 0) {
                            const int shift = static_cast<int>(byte * 8);
                            const int rotate = (64 - shift) & 63;
                            const int lastBit = 63 - shift;
                            emit(0xD3400000U |
                                 (static_cast<uint32_t>(rotate) << 16) |
                                 (static_cast<uint32_t>(lastBit) << 10) |
                                 (10U << 5) | 10U);
                        }
                        emit(threeRegister(0xAA000000U, 9, 9, 10));
                    }
                    if (instruction.opcode == Opcode::LMS && size < 8) {
                        const int lastBit = static_cast<int>(size * 8) - 1;
                        emit(0x93400000U |
                             (static_cast<uint32_t>(lastBit) << 10) |
                             (9U << 5) | 9U);
                    }
                    emitStoreGuestRegister(destination, 9);
                    break;
                }
                case Opcode::ST:
                    requireOperandCount(instruction, 3);
                    emitStore(instruction);
                    break;
                case Opcode::AND: binary(0x8A000000U); break;
                case Opcode::OR: binary(0xAA000000U); break;
                case Opcode::XOR: binary(0xCA000000U); break;
                case Opcode::ADD: binary(0x8B000000U); break;
                case Opcode::SUB: binary(0xCB000000U); break;
                case Opcode::MUL:
                case Opcode::MULS:
                    binary(0x9B007C00U);
                    break;
                case Opcode::DIV:
                case Opcode::DIVS: {
                    requireOperandCount(instruction, 2);
                    const int destination = guestRegisterIndex(instruction, 0);
                    const int divisor = guestRegisterIndex(instruction, 1);
                    emitLoadGuestRegister(destination, 9);
                    emitLoadGuestRegister(divisor, 10);
                    emitCompareZero(10);
                    const std::size_t nonzero = emitLocalBranchPlaceholder(1);
                    emit(0xD4200000U); // brk #0, matching native divide-by-zero failure
                    patchLocalBranch(nonzero, code_.size(), 1, "ARM division-by-zero guard");
                    emit(threeRegister(instruction.opcode == Opcode::DIV
                                           ? 0x9AC00800U : 0x9AC00C00U,
                                       9, 9, 10));
                    emitStoreGuestRegister(destination, 9);
                    break;
                }
                case Opcode::ADDI:
                case Opcode::SUBI: {
                    requireOperandCount(instruction, 2);
                    const int destination = guestRegisterIndex(instruction, 0);
                    emitLoadGuestRegister(destination, 9);
                    emitLoadImmediate(10, static_cast<uint64_t>(immediate(instruction, 1)));
                    emit(threeRegister(instruction.opcode == Opcode::ADDI
                                           ? 0x8B000000U : 0xCB000000U,
                                       9, 9, 10));
                    emitStoreGuestRegister(destination, 9);
                    break;
                }
                case Opcode::LSH:
                case Opcode::RSH:
                case Opcode::RSHS: {
                    requireOperandCount(instruction, 2);
                    const int destination = guestRegisterIndex(instruction, 0);
                    const int64_t shift = immediate(instruction, 1);
                    if (shift < 0 || shift > 63) {
                        throw std::invalid_argument("Shift must be between 0 and 63");
                    }
                    emitLoadGuestRegister(destination, 9);
                    emitLoadImmediate(10, static_cast<uint64_t>(shift));
                    const uint32_t operation = instruction.opcode == Opcode::LSH ? 0x9AC02000U :
                        instruction.opcode == Opcode::RSH ? 0x9AC02400U : 0x9AC02800U;
                    emit(threeRegister(operation, 9, 9, 10));
                    emitStoreGuestRegister(destination, 9);
                    break;
                }
                case Opcode::CMP:
                case Opcode::CMPS: {
                    requireOperandCount(instruction, 2);
                    const int lhs = guestRegisterIndex(instruction, 0);
                    const int rhs = guestRegisterIndex(instruction, 1);
                    emitLoadGuestRegister(lhs, 9);
                    emitLoadGuestRegister(rhs, 10);
                    emitCompare(9, 10);
                    const int lessCondition = instruction.opcode == Opcode::CMP ? 3 : 11;
                    const std::size_t equal = emitLocalBranchPlaceholder(0);
                    const std::size_t less = emitLocalBranchPlaceholder(lessCondition);
                    emitLoadImmediate(9, 2);
                    emitStoreCondition(9);
                    const std::size_t greaterDone = emitLocalBranchPlaceholder(-1);
                    const std::size_t lessOffset = code_.size();
                    emitLoadImmediate(9, 1);
                    emitStoreCondition(9);
                    const std::size_t lessDone = emitLocalBranchPlaceholder(-1);
                    const std::size_t equalOffset = code_.size();
                    emitLoadImmediate(9, 0);
                    emitStoreCondition(9);
                    const std::size_t done = code_.size();
                    patchLocalBranch(equal, equalOffset, 0, "ARM comparison equal branch");
                    patchLocalBranch(less, lessOffset, lessCondition, "ARM comparison less branch");
                    patchLocalBranch(greaterDone, done, -1, "ARM comparison greater branch");
                    patchLocalBranch(lessDone, done, -1, "ARM comparison less completion");
                    break;
                }
                case Opcode::BRU:
                    requireOperandCount(instruction, 1);
                    emitBranch(-1, branchLabel(instruction, 0));
                    break;
                case Opcode::BRC: {
                    requireOperandCount(instruction, 2);
                    const uint8_t condition = branchCondition(instruction, 1);
                    emitLoadCondition(9);
                    emitLoadImmediate(10, condition);
                    emitCompare(9, 10);
                    const std::size_t notTaken = emitLocalBranchPlaceholder(1);
                    emitBranch(-1, branchLabel(instruction, 0));
                    patchLocalBranch(notTaken, code_.size(), 1, "ARM conditional branch skip");
                    break;
                }
                case Opcode::WRTE:
                    requireOperandCount(instruction, 1);
                    emitTextWrite(instruction);
                    break;
                case Opcode::EXIT:
                    requireOperandCount(instruction, 0);
                    emitExit();
                    break;
                case Opcode::DEF:
                    throw std::invalid_argument("DEF must be represented in the data section");
            }
        }

        void buildData() {
            for (const auto& entry : program_.dataSection) {
                if (!entry.label.empty()) {
                    dataLabels_[entry.label] = data_.size();
                }
                if (entry.value.type == Type::Text) {
                    for (unsigned char byte : entry.value.textValue) {
                        data_.push_back(byte);
                    }
                    data_.push_back(0);
                } else {
                    append64(data_, static_cast<uint64_t>(entry.value.numericalValue));
                }
            }
            programDataSize_ = data_.size();
            if (stateSnapshotFd_ && programDataSize_ > UINT32_MAX) {
                throw std::invalid_argument("ARM state snapshots support at most 4 GiB of program storage");
            }
            data_.resize(data_.size() + (GuestRegisterCount - DirectGuestRegisterCount) * 8, 0);
            conditionOffset_ = data_.size();
            data_.resize(data_.size() + 8, 0);
            if (stateSnapshotFd_) {
                snapshotOffset_ = data_.size();
                data_.insert(data_.end(), {'S', 'A', 'S', 'M', 'S', 'T', '3', 0});
                append64(data_, static_cast<uint64_t>(programDataSize_));
                data_.resize(data_.size() + GuestRegisterCount * 8 + 8, 0);
            }
            boundsMessageOffset_ = data_.size();
            data_.insert(data_.end(), NativeBoundsMessage,
                         NativeBoundsMessage + NativeBoundsMessageLength);
        }

        void rejectStaticallyInvalidOperations() const {
            ::rejectStaticallyInvalidOperations(
                program_, dataLabels_, data_, programDataSize_, "ARM");
        }

        void buildCode() {
            // SimpleASM does not define initial register values. Zero the directly
            // mapped registers so that they start the same way as the spilled
            // registers, whose slots live in zero-filled data.
            for (int guest = 0; guest < DirectGuestRegisterCount; ++guest) {
                emitMove(nativeRegister(guest), 31);
            }
            for (const auto& instruction : program_.codeSection) {
                if (instruction.label) {
                    codeLabels_[*instruction.label] = code_.size();
                }
                emitInstruction(instruction);
            }
            emitExit();
            emitBoundsTrap();
        }

        void resolveFixups(std::size_t dataFileOffset) {
            for (const auto& fixup : branchFixups_) {
                const auto target = codeLabels_.find(fixup.label);
                if (target == codeLabels_.end()) {
                    throw std::invalid_argument("Unknown code label: " + fixup.label);
                }
                const uint32_t value = branchInstruction(
                    fixup.instructionOffset, target->second, fixup.condition);
                for (unsigned int shift = 0; shift < 32; shift += 8) {
                    code_[fixup.instructionOffset + shift / 8] =
                        static_cast<uint8_t>(value >> shift);
                }
            }
            for (const auto& fixup : addressFixups_) {
                const int64_t dataBase = static_cast<int64_t>(ImageBase) +
                                         static_cast<int64_t>(dataFileOffset);
                if (fixup.dataOffset > 0 &&
                    dataBase > INT64_MAX - fixup.dataOffset) {
                    throw std::invalid_argument("Data-label displacement overflow");
                }
                const int64_t targetAddress = dataBase + fixup.dataOffset;
                const int64_t instructionAddress = static_cast<int64_t>(ImageBase) +
                    static_cast<int64_t>(CodeFileOffset + fixup.adrpOffset);
                const int64_t pageDelta =
                    (targetAddress & ~INT64_C(0xFFF)) -
                    (instructionAddress & ~INT64_C(0xFFF));
                const int64_t pageImmediate = pageDelta / 4096;
                if (pageImmediate < -(INT64_C(1) << 20) ||
                    pageImmediate >= (INT64_C(1) << 20)) {
                    throw std::invalid_argument("ARM data reference is out of ADRP range");
                }
                const uint32_t encodedPages =
                    static_cast<uint32_t>(pageImmediate) & 0x1FFFFFU;
                uint32_t adrp = 0x90000000U |
                    ((encodedPages & 3U) << 29) |
                    (((encodedPages >> 2) & 0x7FFFFU) << 5) |
                    (code_[fixup.adrpOffset] & 0x1FU);
                const uint32_t low = static_cast<uint32_t>(targetAddress) & 0xFFFU;
                const uint32_t add = 0x91000000U | (low << 10) |
                    ((adrp & 0x1FU) << 5) | (adrp & 0x1FU);
                for (unsigned int shift = 0; shift < 32; shift += 8) {
                    code_[fixup.adrpOffset + shift / 8] =
                        static_cast<uint8_t>(adrp >> shift);
                    code_[fixup.addOffset + shift / 8] =
                        static_cast<uint8_t>(add >> shift);
                }
            }
        }

        std::vector<uint8_t> buildElf() {
            const std::size_t dataFileOffset = alignTo(CodeFileOffset + code_.size(), ElfPageSize);
            resolveFixups(dataFileOffset);
            return buildStaticElfImage(ElfMachineAArch64, ImageBase, CodeFileOffset, dataFileOffset, code_, data_);
        }

    public:
        explicit ARMCodeGenerator(const Program& program, std::optional<int> stateSnapshotFd)
            : program_(program), stateSnapshotFd_(stateSnapshotFd) {}

        std::vector<uint8_t> generate() {
            buildData();
            rejectStaticallyInvalidOperations();
            buildCode();
            return buildElf();
        }
};

class ARMEmitter final : public Emitter {
    private:
        std::optional<int> stateSnapshotFd_;

    public:
        explicit ARMEmitter(std::optional<int> stateSnapshotFd = std::nullopt)
            : stateSnapshotFd_(stateSnapshotFd) {}

        std::vector<uint8_t> emit(const Program& program) const override {
            return ARMCodeGenerator(program, stateSnapshotFd_).generate();
        }
};

class PythonCodeGenerator {
    private:
        static constexpr int ConditionRegisterIndex = 16;

        const Program& program_;
        std::vector<uint8_t> data_;
        std::map<std::string, std::size_t> dataLabels_;
        std::map<std::string, std::size_t> codeLabels_;
        std::ostringstream script_;

        static std::string stringLiteral(const std::string& value) {
            static constexpr char hexDigits[] = "0123456789abcdef";
            std::string result = "'";
            for (unsigned char ch : value) {
                switch (ch) {
                    case '\\': result += "\\\\"; break;
                    case '\'': result += "\\'"; break;
                    case '\n': result += "\\n"; break;
                    case '\r': result += "\\r"; break;
                    case '\t': result += "\\t"; break;
                    case '\b': result += "\\b"; break;
                    case '\f': result += "\\f"; break;
                    default:
                        if (ch < 0x20 || ch == 0x7f) {
                            result += "\\x";
                            result += hexDigits[ch >> 4];
                            result += hexDigits[ch & 0x0f];
                        } else {
                            result += static_cast<char>(ch);
                        }
                }
            }
            result += '\'';
            return result;
        }

        static const Operand& operandAt(const Instruction& instruction, std::size_t index) {
            if (index >= instruction.operands.size()) {
                throw std::invalid_argument(opcodeName(instruction.opcode) + " has too few operands");
            }
            return instruction.operands[index];
        }

        static void requireOperandCount(const Instruction& instruction, std::size_t count) {
            if (instruction.operands.size() != count) {
                throw std::invalid_argument(opcodeName(instruction.opcode) + " requires " +
                                            std::to_string(count) + " operands");
            }
        }

        static Register registerOperand(const Instruction& instruction, std::size_t index) {
            const auto* reg = std::get_if<Register>(&operandAt(instruction, index));
            if (!reg || *reg == Register::Rc) {
                throw std::invalid_argument(opcodeName(instruction.opcode) + " operand " +
                                            std::to_string(index + 1) + " must be a general register");
            }
            return *reg;
        }

        static int64_t immediate(const Instruction& instruction, std::size_t index) {
            const auto* value = std::get_if<Immediate>(&operandAt(instruction, index));
            if (!value || value->type == Type::Text) {
                throw std::invalid_argument(opcodeName(instruction.opcode) + " operand " +
                                            std::to_string(index + 1) + " must be a numeric immediate");
            }
            return value->numericalValue;
        }

        static std::string registerExpression(const Instruction& instruction, std::size_t index) {
            const Register reg = registerOperand(instruction, index);
            return "registers[" + std::to_string(static_cast<int>(reg)) + "]";
        }

        std::string addressExpression(const Instruction& instruction, std::size_t index) const {
            const auto* address = std::get_if<Address>(&operandAt(instruction, index));
            if (!address || (!address->label && !address->baseRegister)) {
                throw std::invalid_argument(opcodeName(instruction.opcode) + " operand " +
                                            std::to_string(index + 1) + " must be an address");
            }

            std::ostringstream expression;
            expression << "address_of(";
            if (address->label) {
                if (dataLabels_.find(*address->label) == dataLabels_.end()) {
                    throw std::invalid_argument("Unknown data label in address: " + *address->label);
                }
                expression << stringLiteral(*address->label) << ", None";
            } else {
                if (*address->baseRegister == Register::Rc) {
                    throw std::invalid_argument("Invalid SimpleASM address base register");
                }
                expression << "None, " << static_cast<int>(*address->baseRegister);
            }
            expression << ", " << address->displacement << ", registers, data_labels)";
            return expression.str();
        }

        std::string branchLabel(const Instruction& instruction, std::size_t index) const {
            const Operand& operand = operandAt(instruction, index);
            std::string label;
            if (const auto* address = std::get_if<Address>(&operand); address && address->label) {
                label = *address->label;
            } else if (const auto* value = std::get_if<std::string>(&operand)) {
                label = *value;
            } else {
                throw std::invalid_argument(opcodeName(instruction.opcode) + " operand " +
                                            std::to_string(index + 1) + " must be a code label");
            }
            if (codeLabels_.find(label) == codeLabels_.end()) {
                throw std::invalid_argument("Unknown code label: " + label);
            }
            return label;
        }

        static std::string branchCondition(const Instruction& instruction, std::size_t index) {
            const Operand& operand = operandAt(instruction, index);
            if (const auto* value = std::get_if<std::string>(&operand)) {
                if (value->size() != 2 ||
                    !std::all_of(value->begin(), value->end(), [](char ch) { return ch == '0' || ch == '1'; })) {
                    throw std::invalid_argument("BRC condition must be a 2-bit condition code");
                }
                return "int(" + stringLiteral(*value) + ", 2)";
            }
            if (const auto* value = std::get_if<Immediate>(&operand);
                value && value->type != Type::Text && value->numericalValue >= 0 && value->numericalValue <= 3) {
                return std::to_string(value->numericalValue);
            }
            throw std::invalid_argument("BRC condition must be a 2-bit condition code");
        }

        void emitSetRegister(const Instruction& instruction, std::size_t index, const std::string& value) {
            const Register reg = registerOperand(instruction, index);
            script_ << "            set_register(registers, " << static_cast<int>(reg) << ", " << value << ")\n";
        }

        void emitNext() {
            script_ << "            pc += 1\n";
        }

        void emitBinary(const Instruction& instruction, const char* operation, bool signedOperands = false) {
            requireOperandCount(instruction, 2);
            const std::string left = registerExpression(instruction, 0);
            const std::string right = registerExpression(instruction, 1);
            const std::string lhs = signedOperands ? "signed64(" + left + ")" : left;
            const std::string rhs = signedOperands ? "signed64(" + right + ")" : right;
            emitSetRegister(instruction, 0, lhs + " " + operation + " " + rhs);
            emitNext();
        }

        void emitInstruction(const Instruction& instruction, std::size_t index) {
            script_ << "        " << (index == 0 ? "if" : "elif") << " pc == " << index << ":\n";
            switch (instruction.opcode) {
                case Opcode::LI:
                    requireOperandCount(instruction, 2);
                    if (const auto* value = std::get_if<Immediate>(&operandAt(instruction, 1));
                        value && value->type != Type::Text) {
                        emitSetRegister(instruction, 0, std::to_string(value->numericalValue));
                    } else {
                        throw std::invalid_argument("LI operand 2 must be a numeric immediate");
                    }
                    emitNext();
                    break;
                case Opcode::LR:
                    requireOperandCount(instruction, 2);
                    emitSetRegister(instruction, 0, registerExpression(instruction, 1));
                    emitNext();
                    break;
                case Opcode::LA:
                    requireOperandCount(instruction, 2);
                    emitSetRegister(instruction, 0, addressExpression(instruction, 1));
                    emitNext();
                    break;
                case Opcode::LMU:
                case Opcode::LMS: {
                    requireOperandCount(instruction, 3);
                    const int64_t size = immediate(instruction, 2);
                    if (size < 1 || size > 8) {
                        throw std::invalid_argument(opcodeName(instruction.opcode) +
                                                    " size must be between 1 and 8 bytes");
                    }
                    const std::string read = "read_memory(memory, " + addressExpression(instruction, 1) + ", " +
                                             std::to_string(size) + ", " +
                                             (instruction.opcode == Opcode::LMS ? "True" : "False") + ")";
                    emitSetRegister(instruction, 0, read);
                    emitNext();
                    break;
                }
                case Opcode::ST: {
                    requireOperandCount(instruction, 3);
                    const int64_t size = immediate(instruction, 2);
                    if (size < 1 || size > 8) {
                        throw std::invalid_argument("ST size must be between 1 and 8 bytes");
                    }
                    script_ << "            write_memory(memory, " << addressExpression(instruction, 1) << ", "
                            << registerExpression(instruction, 0) << ", " << size << ")\n";
                    emitNext();
                    break;
                }
                case Opcode::AND: emitBinary(instruction, "&"); break;
                case Opcode::OR: emitBinary(instruction, "|"); break;
                case Opcode::XOR: emitBinary(instruction, "^"); break;
                case Opcode::ADD: emitBinary(instruction, "+"); break;
                case Opcode::SUB: emitBinary(instruction, "-"); break;
                case Opcode::MUL: emitBinary(instruction, "*"); break;
                case Opcode::MULS: emitBinary(instruction, "*", true); break;
                case Opcode::DIV:
                case Opcode::DIVS: {
                    requireOperandCount(instruction, 2);
                    const std::string lhs = registerExpression(instruction, 0);
                    const std::string rhs = registerExpression(instruction, 1);
                    if (instruction.opcode == Opcode::DIV) {
                        emitSetRegister(instruction, 0, lhs + " // " + rhs);
                    } else {
                        emitSetRegister(instruction, 0, "signed_divide(" + lhs + ", " + rhs + ")");
                    }
                    emitNext();
                    break;
                }
                case Opcode::ADDI:
                case Opcode::SUBI: {
                    requireOperandCount(instruction, 2);
                    const int64_t value = immediate(instruction, 1);
                    emitSetRegister(instruction, 0, registerExpression(instruction, 0) +
                                                        (instruction.opcode == Opcode::ADDI ? " + " : " - ") +
                                                        std::to_string(value));
                    emitNext();
                    break;
                }
                case Opcode::LSH:
                case Opcode::RSH:
                case Opcode::RSHS: {
                    requireOperandCount(instruction, 2);
                    const int64_t shift = immediate(instruction, 1);
                    if (shift < 0 || shift > 63) {
                        throw std::invalid_argument(opcodeName(instruction.opcode) +
                                                    " shift must be between 0 and 63");
                    }
                    const std::string value = registerExpression(instruction, 0);
                    std::string shifted = value + (instruction.opcode == Opcode::LSH ? " << " : " >> ") +
                                          std::to_string(shift);
                    if (instruction.opcode == Opcode::RSHS) {
                        shifted = "signed64(" + value + ") >> " + std::to_string(shift);
                    }
                    emitSetRegister(instruction, 0, shifted);
                    emitNext();
                    break;
                }
                case Opcode::CMP:
                case Opcode::CMPS: {
                    requireOperandCount(instruction, 2);
                    const std::string left = registerExpression(instruction, 0);
                    const std::string right = registerExpression(instruction, 1);
                    const bool isSigned = instruction.opcode == Opcode::CMPS;
                    const std::string lhs = isSigned ? "signed64(" + left + ")" : left;
                    const std::string rhs = isSigned ? "signed64(" + right + ")" : right;
                    script_ << "            registers[" << ConditionRegisterIndex << "] = 0 if " << lhs << " == "
                            << rhs << " else (1 if " << lhs << " < " << rhs << " else 2)\n";
                    emitNext();
                    break;
                }
                case Opcode::BRU: {
                    requireOperandCount(instruction, 1);
                    const std::string label = branchLabel(instruction, 0);
                    script_ << "            pc = code_labels[" << stringLiteral(label) << "]\n";
                    break;
                }
                case Opcode::BRC: {
                    requireOperandCount(instruction, 2);
                    const std::string label = branchLabel(instruction, 0);
                    const std::string condition = branchCondition(instruction, 1);
                    script_ << "            if registers[" << ConditionRegisterIndex << "] == " << condition << ":\n"
                            << "                pc = code_labels[" << stringLiteral(label) << "]\n"
                            << "            else:\n"
                            << "                pc += 1\n";
                    break;
                }
                case Opcode::WRTE:
                    requireOperandCount(instruction, 1);
                    script_ << "            write_text(memory, " << addressExpression(instruction, 0) << ")\n";
                    emitNext();
                    break;
                case Opcode::EXIT:
                    requireOperandCount(instruction, 0);
                    script_ << "            break\n";
                    break;
                case Opcode::DEF:
                    throw std::invalid_argument("DEF must be represented in the data section");
            }
        }

        void buildData() {
            for (const auto& entry : program_.dataSection) {
                if (!entry.label.empty()) {
                    dataLabels_[entry.label] = data_.size();
                }
                if (entry.value.type == Type::Text) {
                    for (unsigned char byte : entry.value.textValue) {
                        data_.push_back(byte);
                    }
                    data_.push_back(0);
                } else {
                    append64(data_, static_cast<uint64_t>(entry.value.numericalValue));
                }
            }
        }

        void rejectStaticallyInvalidOperations() const {
            ::rejectStaticallyInvalidOperations(
                program_, dataLabels_, data_, data_.size(), "Python");
        }

        void buildCodeLabels() {
            // Python branches jump to instruction indices, so every label must be
            // known before the dispatch loop is emitted.
            for (std::size_t index = 0; index < program_.codeSection.size(); ++index) {
                if (program_.codeSection[index].label) {
                    codeLabels_[*program_.codeSection[index].label] = index;
                }
            }
        }

        void emitRuntime() {
            script_ << "#!/usr/bin/env python3\n"
                       "\"\"\"Generated Python emulator for a SimpleASM program.\"\"\"\n"
                       "import sys\n\n"
                       "MASK64 = (1 << 64) - 1\n\n"
                       "def signed64(value):\n"
                       "    value &= MASK64\n"
                       "    return value - (1 << 64) if value & (1 << 63) else value\n\n"
                       "def set_register(registers, index, value):\n"
                       "    registers[index] = value & (3 if index == 16 else MASK64)\n\n"
                       "def signed_divide(left, right):\n"
                       "    left, right = signed64(left), signed64(right)\n"
                       "    if right == 0:\n"
                       "        raise ZeroDivisionError('SimpleASM signed division by zero')\n"
                       "    if left == -(1 << 63) and right == -1:\n"
                       "        return left\n"
                       "    quotient = abs(left) // abs(right)\n"
                       "    return -quotient if (left < 0) != (right < 0) else quotient\n\n"
                       "def address_of(label, base_register, displacement, registers, data_labels):\n"
                       "    if label is not None:\n"
                       "        return data_labels[label] + displacement\n"
                       "    return registers[base_register] + displacement\n\n"
                       "def ensure_memory_range(memory, address, size):\n"
                       "    if address < 0 or size < 0 or address + size > len(memory):\n"
                       "        raise IndexError('SimpleASM memory access out of bounds')\n\n"
                       "def read_memory(memory, address, size, signed=False):\n"
                       "    ensure_memory_range(memory, address, size)\n"
                       "    return int.from_bytes(memory[address:address + size], 'little', signed=signed)\n\n"
                       "def write_memory(memory, address, value, size):\n"
                       "    ensure_memory_range(memory, address, size)\n"
                       "    mask = (1 << (size * 8)) - 1\n"
                       "    memory[address:address + size] = (value & mask).to_bytes(size, 'little')\n\n"
                       "def write_text(memory, address):\n"
                       "    if address < 0 or address >= len(memory):\n"
                       "        raise IndexError('SimpleASM text address out of bounds')\n"
                       "    end = memory.find(b'\\0', address)\n"
                       "    if end < 0:\n"
                       "        end = len(memory)\n"
                       "    sys.stdout.write(bytes(memory[address:end]).decode('utf-8'))\n\n";
        }

        void emitProgramState() {
            script_ << "def main():\n"
                       "    registers = [0] * 17\n"
                       "    memory = bytearray([";
            for (std::size_t i = 0; i < data_.size(); ++i) {
                if (i != 0) {
                    script_ << ", ";
                }
                script_ << static_cast<unsigned int>(data_[i]);
            }
            script_ << "])\n"
                       "    data_labels = {\n";
            for (const auto& label : dataLabels_) {
                script_ << "        " << stringLiteral(label.first) << ": " << label.second << ",\n";
            }
            script_ << "    }\n"
                       "    code_labels = {\n";
            for (const auto& label : codeLabels_) {
                script_ << "        " << stringLiteral(label.first) << ": " << label.second << ",\n";
            }
            script_ << "    }\n";
        }

        void buildCode() {
            script_ << "    pc = 0\n"
                       "    while 0 <= pc < " << program_.codeSection.size() << ":\n";
            if (program_.codeSection.empty()) {
                script_ << "        break\n";
                return;
            }
            for (std::size_t index = 0; index < program_.codeSection.size(); ++index) {
                emitInstruction(program_.codeSection[index], index);
            }
            script_ << "        else:\n"
                       "            raise RuntimeError('Invalid SimpleASM program counter: {}'.format(pc))\n";
        }

        void emitEpilogue() {
            script_ << "    print()\n"
                       "    print('Return code (R0): {}'.format(registers[0]))\n"
                       "    print('Final register values:')\n"
                       "    for register_index in range(16):\n"
                       "        print('  R{}: {}'.format(register_index, registers[register_index]))\n"
                       "    print('  Rc: {}'.format(registers[16]))\n"
                       "    print('Storage contents (hex): {}'.format(memory.hex()))\n"
                       "    return registers[0] & 0xff\n\n"
                       "if __name__ == '__main__':\n"
                       "    sys.exit(main())\n";
        }

        std::vector<uint8_t> buildScript() {
            emitRuntime();
            emitProgramState();
            buildCode();
            emitEpilogue();
            const std::string output = script_.str();
            return std::vector<uint8_t>(output.begin(), output.end());
        }

    public:
        explicit PythonCodeGenerator(const Program& program) : program_(program) {}

        std::vector<uint8_t> generate() {
            buildData();
            rejectStaticallyInvalidOperations();
            buildCodeLabels();
            return buildScript();
        }
};

class PythonEmitter final : public Emitter {
    public:
        std::vector<uint8_t> emit(const Program& program) const override {
            return PythonCodeGenerator(program).generate();
        }
};

std::unique_ptr<Emitter> createEmitter(Architecture architecture,
                                       std::optional<int> x86StateSnapshotFd = std::nullopt,
                                       std::optional<int> armStateSnapshotFd = std::nullopt) {
    switch (architecture) {
        case Architecture::X86:
            return std::make_unique<X86Emitter>(x86StateSnapshotFd);
        case Architecture::ARM:
            return std::make_unique<ARMEmitter>(armStateSnapshotFd);
        case Architecture::Python:
            return std::make_unique<PythonEmitter>();
    }

    throw std::invalid_argument("Unsupported target architecture");
}

// ============================================================================
// 3. Frontend / Parser
// ============================================================================

// Per-file parser object
class Parser {
    public:
        explicit Parser(std::string fileName) : filename_(std::move(fileName)) {}
        Program parse() {
            return parse_();
        }

    private:
        std::string filename_;

        static void trim_(std::string& s) {
            auto start = std::find_if(s.begin(), s.end(), [](unsigned char ch) {
                return !std::isspace(ch);
            });
            if (start == s.end()) {
                s.clear();
                return;
            }
            s.erase(s.begin(), start);
            auto end = std::find_if(s.rbegin(), s.rend(), [](unsigned char ch) {
                return !std::isspace(ch);
            }).base();
            s.erase(end, s.end());
        }

        Program parse_() {
            std::ifstream file(filename_);
            if (!file.is_open()) {
                throw std::runtime_error("Could not open file: " + filename_);
            }

            Program program;
            std::string currLine;
            bool inData = false;
            bool inCode = false;

            while (std::getline(file, currLine)) {
                trim_(currLine);
                if (currLine.empty() || currLine[0] == '*') {
                    continue;
                }

                if (currLine == ".DATA") {
                    inData = true;
                    inCode = false;
                    continue;
                }
                if (currLine == ".CODE") {
                    inData = false;
                    inCode = true;
                    continue;
                }

                if (inData) {
                    parseData_(program, currLine);
                } else if (inCode) {
                    parseCode_(program, currLine);
                } else {
                    throw std::runtime_error("Expected .DATA or .CODE before: " + currLine);
                }
            }

            validateProgram_(program);
            return program;
        }

        static const std::map<std::string, Opcode>& opcodeTable_() {
            static const std::map<std::string, Opcode> opcodes = {
                {"DEF", Opcode::DEF}, {"LI", Opcode::LI}, {"LR", Opcode::LR}, {"LA", Opcode::LA},
                {"LMU", Opcode::LMU}, {"LMS", Opcode::LMS}, {"ST", Opcode::ST}, {"AND", Opcode::AND},
                {"OR", Opcode::OR}, {"XOR", Opcode::XOR}, {"LSH", Opcode::LSH}, {"RSH", Opcode::RSH},
                {"RSHS", Opcode::RSHS}, {"ADD", Opcode::ADD}, {"ADDI", Opcode::ADDI}, {"SUB", Opcode::SUB},
                {"SUBI", Opcode::SUBI}, {"MUL", Opcode::MUL}, {"MULS", Opcode::MULS}, {"DIV", Opcode::DIV},
                {"DIVS", Opcode::DIVS}, {"CMP", Opcode::CMP}, {"CMPS", Opcode::CMPS}, {"BRU", Opcode::BRU},
                {"BRC", Opcode::BRC}, {"EXIT", Opcode::EXIT}, {"WRTE", Opcode::WRTE}
            };
            return opcodes;
        }

        static bool isOpcode_(const std::string& text) {
            return opcodeTable_().find(text) != opcodeTable_().end();
        }

        static Opcode stringToOpcode_(const std::string& opcodeText) {
            const auto& opcodes = opcodeTable_();
            const auto it = opcodes.find(opcodeText);
            if (it == opcodes.end()) {
                throw std::runtime_error("Unknown instruction opcode: " + opcodeText);
            }
            return it->second;
        }

        static void addLabel_(Program& program, const std::string& label, uint64_t index) {
            if (!label.empty() && !program.symbolTable.emplace(label, index).second) {
                throw std::runtime_error("Duplicate label: " + label);
            }
        }

        static void validateLabel_(const std::string& label) {
            if (label.empty() || !std::isupper(static_cast<unsigned char>(label.front()))) {
                throw std::runtime_error("Invalid label: " + label);
            }
            for (unsigned char ch : label) {
                if (!std::isupper(ch) && !std::isdigit(ch) && ch != '_') {
                    throw std::runtime_error("Invalid label: " + label);
                }
            }
        }

        static Immediate parseImmediate_(const std::string& token) {
            if (token.empty()) {
                throw std::runtime_error("Empty immediate value");
            }

            Immediate immediate;
            const char prefix = token.front();
            const std::string payload = token.substr(1);

            switch (prefix) {
                case 'd':
                    immediate.type = Type::Decimal;
                    return parseNumericImmediate_(token, payload, 10, immediate.type);
                case 'b':
                    immediate.type = Type::Binary;
                    return parseNumericImmediate_(token, payload, 2, immediate.type);
                case 'x':
                    immediate.type = Type::Hex;
                    return parseNumericImmediate_(token, payload, 16, immediate.type);
                case 't':
                    immediate.type = Type::Text;
                    if (payload.size() < 2 || payload.front() != '\'' || payload.back() != '\'') {
                        throw std::runtime_error("Text immediate must be enclosed in single quotes: " + token);
                    }
                    immediate.textValue = payload.substr(1, payload.size() - 2);
                    break;
                default:
                    throw std::runtime_error("Invalid immediate prefix: " + token);
            }
            return immediate;
        }

        // Numeric immediates name a 64-bit value. Unsigned values up to 2^64 - 1
        // (for example xFFFFFFFFFFFFFFFF) are stored as their two's-complement bit
        // pattern; negative values go down to -2^63.
        static Immediate parseNumericImmediate_(const std::string& token, const std::string& payload,
                                                int base, Type type) {
            std::size_t start = 0;
            bool negative = false;
            if (!payload.empty() && (payload[0] == '-' || payload[0] == '+')) {
                negative = payload[0] == '-';
                start = 1;
            }
            const std::string digits = payload.substr(start);
            const auto isDigit = [base](unsigned char ch) {
                if (base == 2) return ch == '0' || ch == '1';
                if (base == 10) return std::isdigit(ch) != 0;
                return std::isxdigit(ch) != 0;
            };
            if (digits.empty() || !std::all_of(digits.begin(), digits.end(), isDigit)) {
                throw std::runtime_error("Invalid numeric immediate: " + token);
            }

            uint64_t magnitude = 0;
            try {
                magnitude = std::stoull(digits, nullptr, base);
            } catch (const std::out_of_range&) {
                throw std::runtime_error("Numeric immediate is out of range: " + token);
            }
            constexpr uint64_t MostNegativeMagnitude = uint64_t{1} << 63;
            if (negative && magnitude > MostNegativeMagnitude) {
                throw std::runtime_error("Numeric immediate is out of range: " + token);
            }

            Immediate immediate;
            immediate.type = type;
            immediate.numericalValue =
                static_cast<int64_t>(negative ? uint64_t{0} - magnitude : magnitude);
            return immediate;
        }

        static Register parseRegister_(const std::string& regStr) {
            if (regStr == "Rc") {
                return Register::Rc;
            }

            if (regStr.size() > 1 && regStr[0] == 'R') {
                const std::string regNumText = regStr.substr(1);
                const bool allDigits = std::all_of(
                    regNumText.begin(), regNumText.end(), [](unsigned char ch) {
                        return std::isdigit(ch);
                    });
                const bool canonical = regNumText == "0" ||
                    (!regNumText.empty() && regNumText.front() >= '1' && regNumText.front() <= '9');
                if (allDigits && canonical && regNumText.size() <= 2) {
                    const int regNum = std::stoi(regNumText);
                    if (regNum <= 15) {
                        return static_cast<Register>(regNum);
                    }
                }
            }

            throw std::runtime_error("Invalid register identifier: " + regStr);
        }

        static Address parseAddress_(const std::string& token) {
            Address addr;

            auto parseDisplacement = [&](const std::string& expression, std::size_t opPos) {
                std::string valueText = expression.substr(opPos + 1);
                trim_(valueText);
                const Immediate immediate = parseImmediate_(valueText);
                if (immediate.type == Type::Text) {
                    throw std::runtime_error("Address displacement must be numeric: " + token);
                }
                if (expression[opPos] == '-') {
                    if (immediate.numericalValue == INT64_MIN) {
                        throw std::runtime_error("Address displacement is out of range: " + token);
                    }
                    addr.displacement = -immediate.numericalValue;
                } else {
                    addr.displacement = immediate.numericalValue;
                }
            };

            if (token.size() >= 3 && token.front() == '[' && token.back() == ']') {
                std::string inner = token.substr(1, token.size() - 2);
                trim_(inner);
                const std::size_t opPos = inner.find_first_of("+-", 1);
                std::string regText = inner.substr(0, opPos);
                trim_(regText);
                addr.baseRegister = parseRegister_(regText);

                if (opPos != std::string::npos) {
                    parseDisplacement(inner, opPos);
                }
                return addr;
            }
            if (token.front() == '[' || token.back() == ']') {
                throw std::runtime_error("Malformed address: " + token);
            }

            const std::size_t opPos = token.find_first_of("+-");
            std::string label = token.substr(0, opPos);
            trim_(label);
            validateLabel_(label);
            addr.label = label;
            if (opPos != std::string::npos) {
                parseDisplacement(token, opPos);
            }
            return addr;
        }

        static Operand parseOperand_(const std::string& operandText) {
            if (operandText == "Rc" ||
                (operandText.size() > 1 && operandText[0] == 'R' &&
                 (std::isdigit(static_cast<unsigned char>(operandText[1])) ||
                  operandText[1] == '+' || operandText[1] == '-'))) {
                return parseRegister_(operandText);
            }
            if (operandText[0] == '[' || operandText.back() == ']' ||
                std::isupper(static_cast<unsigned char>(operandText[0]))) {
                return parseAddress_(operandText);
            }
            if (operandText[0] == 'd' || operandText[0] == 'b' ||
                operandText[0] == 'x' || operandText[0] == 't') {
                return parseImmediate_(operandText);
            }
            return operandText;
        }

        static std::vector<std::string> splitOperands_(const std::string& text) {
            std::vector<std::string> operands;
            std::string operand;
            bool inText = false;
            for (char ch : text) {
                if (ch == '\'') {
                    inText = !inText;
                }
                if (ch == ',' && !inText) {
                    trim_(operand);
                    if (operand.empty()) {
                        throw std::runtime_error("Malformed operand list: " + text);
                    }
                    operands.push_back(operand);
                    operand.clear();
                } else {
                    operand += ch;
                }
            }
            trim_(operand);
            if (!operand.empty()) {
                operands.push_back(operand);
            } else if (!text.empty()) {
                throw std::runtime_error("Malformed operand list: " + text);
            }
            return operands;
        }

        void parseData_(Program& program, const std::string& line) {
            std::istringstream stream(line);
            std::string label;
            std::string valueText;

            if (!(stream >> label)) {
                throw std::runtime_error("Malformed .DATA entry: " + line);
            }
            std::getline(stream, valueText);
            trim_(valueText);
            if (valueText.empty()) {
                throw std::runtime_error("Malformed .DATA entry: " + line);
            }

            validateLabel_(label);
            DataEntry entry;
            entry.label = label;
            entry.value = parseImmediate_(valueText);
            addLabel_(program, label, program.dataSection.size());
            program.dataSection.push_back(entry);
        }

        void parseCode_(Program& program, const std::string& line) {
            std::istringstream stream(line);
            std::string firstToken;
            stream >> firstToken;

            Instruction inst;
            std::string opcodeText;

            if (isOpcode_(firstToken)) {
                opcodeText = firstToken;
            } else {
                std::string nextToken;
                if (stream >> nextToken; !nextToken.empty() && isOpcode_(nextToken)) {
                    validateLabel_(firstToken);
                    inst.label = firstToken;
                    opcodeText = nextToken;
                } else {
                    opcodeText = firstToken;
                }
            }

            inst.opcode = stringToOpcode_(opcodeText);

            std::string operandText;
            std::getline(stream, operandText);
            for (const std::string& operand : splitOperands_(operandText)) {
                inst.operands.push_back(parseOperand_(operand));
            }

            if (inst.opcode == Opcode::DEF) {
                if (inst.operands.size() != 1 || !std::holds_alternative<Immediate>(inst.operands[0])) {
                    throw std::runtime_error("DEF requires exactly one immediate value: " + line);
                }

                const std::string label = inst.label.value_or("");
                addLabel_(program, label, program.dataSection.size());
                program.dataSection.push_back({label, std::get<Immediate>(inst.operands[0])});
                return;
            }

            if (inst.label.has_value()) {
                addLabel_(program, *inst.label, program.codeSection.size());
            }
            program.codeSection.push_back(inst);
        }

        static void requireOperandCount_(const Instruction& instruction, std::size_t count) {
            if (instruction.operands.size() != count) {
                throw std::runtime_error(opcodeName(instruction.opcode) + " requires " +
                                          std::to_string(count) + " operands");
            }
        }

        static void requireRegister_(const Instruction& instruction, std::size_t index) {
            if (!std::holds_alternative<Register>(instruction.operands[index])) {
                throw std::runtime_error(opcodeName(instruction.opcode) + " operand " +
                                          std::to_string(index + 1) + " must be a register");
            }
        }

        static void requireNumericImmediate_(const Instruction& instruction, std::size_t index) {
            const auto* immediate = std::get_if<Immediate>(&instruction.operands[index]);
            if (!immediate || immediate->type == Type::Text) {
                throw std::runtime_error(opcodeName(instruction.opcode) + " operand " +
                                          std::to_string(index + 1) + " must be a numeric immediate");
            }
        }

        static void requireAddress_(const Instruction& instruction, std::size_t index,
                                    const std::map<std::string, bool>& dataLabels) {
            const auto* address = std::get_if<Address>(&instruction.operands[index]);
            if (!address || (!address->label && !address->baseRegister)) {
                throw std::runtime_error(opcodeName(instruction.opcode) + " operand " +
                                          std::to_string(index + 1) + " must be an address");
            }
            if (address->label && dataLabels.find(*address->label) == dataLabels.end()) {
                throw std::runtime_error("Unknown data label in address: " + *address->label);
            }
        }

        static void requireCodeLabel_(const Instruction& instruction, std::size_t index,
                                      const std::map<std::string, bool>& codeLabels) {
            std::string label;
            if (const auto* address = std::get_if<Address>(&instruction.operands[index]);
                address && address->label) {
                label = *address->label;
            } else if (const auto* text = std::get_if<std::string>(&instruction.operands[index])) {
                label = *text;
                validateLabel_(label);
            } else {
                throw std::runtime_error(opcodeName(instruction.opcode) + " operand " +
                                          std::to_string(index + 1) + " must be a code label");
            }
            if (codeLabels.find(label) == codeLabels.end()) {
                throw std::runtime_error("Unknown code label: " + label);
            }
        }

        static void validateInstruction_(const Instruction& instruction,
                                        const std::map<std::string, bool>& dataLabels,
                                        const std::map<std::string, bool>& codeLabels) {
            const auto count = [&](std::size_t required) {
                requireOperandCount_(instruction, required);
            };
            const auto registers = [&](std::size_t required) {
                count(required);
                for (std::size_t index = 0; index < required; ++index) {
                    requireRegister_(instruction, index);
                }
            };

            switch (instruction.opcode) {
                case Opcode::LI:
                    count(2);
                    requireRegister_(instruction, 0);
                    requireNumericImmediate_(instruction, 1);
                    break;
                case Opcode::LR:
                case Opcode::AND:
                case Opcode::OR:
                case Opcode::XOR:
                case Opcode::ADD:
                case Opcode::SUB:
                case Opcode::MUL:
                case Opcode::MULS:
                case Opcode::DIV:
                case Opcode::DIVS:
                case Opcode::CMP:
                case Opcode::CMPS:
                    registers(2);
                    break;
                case Opcode::LA:
                    count(2);
                    requireRegister_(instruction, 0);
                    requireAddress_(instruction, 1, dataLabels);
                    break;
                case Opcode::LMU:
                case Opcode::LMS:
                case Opcode::ST:
                    count(3);
                    requireRegister_(instruction, 0);
                    requireAddress_(instruction, 1, dataLabels);
                    requireNumericImmediate_(instruction, 2);
                    break;
                case Opcode::LSH:
                case Opcode::RSH:
                case Opcode::RSHS:
                case Opcode::ADDI:
                case Opcode::SUBI:
                    count(2);
                    requireRegister_(instruction, 0);
                    requireNumericImmediate_(instruction, 1);
                    break;
                case Opcode::BRU:
                    count(1);
                    requireCodeLabel_(instruction, 0, codeLabels);
                    break;
                case Opcode::BRC: {
                    count(2);
                    requireCodeLabel_(instruction, 0, codeLabels);
                    const Operand& condition = instruction.operands[1];
                    if (const auto* immediate = std::get_if<Immediate>(&condition)) {
                        if (immediate->type == Type::Text ||
                            immediate->numericalValue < 0 || immediate->numericalValue > 3) {
                            throw std::runtime_error("BRC operand 2 must be a condition code from 0 to 3");
                        }
                    } else if (const auto* text = std::get_if<std::string>(&condition)) {
                        if (*text != "0" && *text != "1" && *text != "2" && *text != "3" &&
                            *text != "00" && *text != "01" && *text != "10" && *text != "11") {
                            throw std::runtime_error("BRC operand 2 must be a condition code from 0 to 3");
                        }
                    } else {
                        throw std::runtime_error("BRC operand 2 must be a condition code from 0 to 3");
                    }
                    break;
                }
                case Opcode::WRTE:
                    count(1);
                    requireAddress_(instruction, 0, dataLabels);
                    break;
                case Opcode::EXIT:
                    count(0);
                    break;
                case Opcode::DEF:
                    throw std::runtime_error("DEF is only valid as a data definition");
            }
        }

        static void validateProgram_(const Program& program) {
            std::map<std::string, bool> dataLabels;
            std::map<std::string, bool> codeLabels;
            for (const DataEntry& entry : program.dataSection) {
                if (!entry.label.empty()) {
                    dataLabels.emplace(entry.label, true);
                }
            }
            for (const Instruction& instruction : program.codeSection) {
                if (instruction.label) {
                    codeLabels.emplace(*instruction.label, true);
                }
            }
            for (const Instruction& instruction : program.codeSection) {
                validateInstruction_(instruction, dataLabels, codeLabels);
            }
        }
};

// ============================================================================
// Program Printer and CLI Entry Point
// ============================================================================

static std::string registerName(Register reg) {
    if (reg == Register::Rc) {
        return "Rc";
    }
    return "R" + std::to_string(static_cast<int>(reg));
}

static std::string opcodeName(Opcode opcode) {
    static const std::map<Opcode, std::string> names = {
        {Opcode::DEF, "DEF"}, {Opcode::LI, "LI"}, {Opcode::LR, "LR"}, {Opcode::LA, "LA"},
        {Opcode::LMU, "LMU"}, {Opcode::LMS, "LMS"}, {Opcode::ST, "ST"}, {Opcode::AND, "AND"},
        {Opcode::OR, "OR"}, {Opcode::XOR, "XOR"}, {Opcode::LSH, "LSH"}, {Opcode::RSH, "RSH"},
        {Opcode::RSHS, "RSHS"}, {Opcode::ADD, "ADD"}, {Opcode::ADDI, "ADDI"}, {Opcode::SUB, "SUB"},
        {Opcode::SUBI, "SUBI"}, {Opcode::MUL, "MUL"}, {Opcode::MULS, "MULS"}, {Opcode::DIV, "DIV"},
        {Opcode::DIVS, "DIVS"}, {Opcode::CMP, "CMP"}, {Opcode::CMPS, "CMPS"}, {Opcode::BRU, "BRU"},
        {Opcode::BRC, "BRC"}, {Opcode::EXIT, "EXIT"}, {Opcode::WRTE, "WRTE"}
    };
    auto it = names.find(opcode);
    return it == names.end() ? "<unknown opcode>" : it->second;
}

static void printImmediate(std::ostream& out, const Immediate& immediate) {
    switch (immediate.type) {
        case Type::Decimal:
            out << "Decimal(" << immediate.numericalValue << ")";
            break;
        case Type::Binary:
            out << "Binary(" << immediate.numericalValue << ")";
            break;
        case Type::Hex:
            out << "Hex(" << immediate.numericalValue << ")";
            break;
        case Type::Text:
            out << "Text(\"" << immediate.textValue << "\")";
            break;
    }
}

static void printOperand(std::ostream& out, const Operand& operand) {
    if (const auto* reg = std::get_if<Register>(&operand)) {
        out << registerName(*reg);
    } else if (const auto* immediate = std::get_if<Immediate>(&operand)) {
        printImmediate(out, *immediate);
    } else if (const auto* address = std::get_if<Address>(&operand)) {
        if (address->label) {
            out << *address->label;
            if (address->displacement > 0) {
                out << " + " << address->displacement;
            } else if (address->displacement < 0) {
                out << " - " << static_cast<uint64_t>(-(address->displacement + 1)) + 1;
            }
        } else if (address->baseRegister) {
            out << "[" << registerName(*address->baseRegister);
            if (address->displacement > 0) {
                out << " + " << address->displacement;
            } else if (address->displacement < 0) {
                out << " - " << static_cast<uint64_t>(-(address->displacement + 1)) + 1;
            }
            out << "]";
        } else {
            out << "<invalid address>";
        }
    } else {
        out << std::get<std::string>(operand);
    }
}

static void printProgram(const Program& program, std::ostream& out) {
    out << ".DATA (" << program.dataSection.size() << " entries)\n";
    int entryIndex = 0;
    for (const auto& entry : program.dataSection) {
        out << "  " << entryIndex << ": " << (entry.label.empty() ? "<anonymous>" : entry.label) << " = ";
        printImmediate(out, entry.value);
        out << '\n';
        entryIndex++;
    }

    out << ".CODE (" << program.codeSection.size() << " instructions)\n";
    for (const auto& instruction : program.codeSection) {
        out << "  ";
        if (instruction.label) {
            out << *instruction.label << ": ";
        }
        out << opcodeName(instruction.opcode);
        for (std::size_t i = 0; i < instruction.operands.size(); ++i) {
            out << (i == 0 ? " " : ", ");
            printOperand(out, instruction.operands[i]);
        }
        out << '\n';
    }

    out << "Symbols (" << program.symbolTable.size() << " entries)\n";
    for (const auto& symbol : program.symbolTable) {
        out << "  " << symbol.first << " -> " << symbol.second << '\n';
    }
}

static std::optional<Architecture> parseArchitecture_(const std::string& value) {
    if (value == "x86" || value == "X86") {
        return Architecture::X86;
    }
    if (value == "arm" || value == "ARM") {
        return Architecture::ARM;
    }
    if (value == "python" || value == "Python") {
        return Architecture::Python;
    }
    return std::nullopt;
}

static void printUsage_(const char* argv0) {
    std::cerr << "Usage: " << argv0 << " [--emit <target>] [-o <output_file>] <source_file.sasm>\n"
              << "Targets: print, x86, arm, python\n"
              << "Default target: print (prints the parsed program)\n"
              << "Debugging options:\n"
              << "       --x86-state-fd <fd> writes an x86 final-state snapshot to <fd>\n"
              << "       --arm-state-fd <fd> writes an ARM final-state snapshot to <fd>\n";
}

int main(int argc, char* argv[]) {
    // GCC's -Wmaybe-uninitialized misfires on std::optional<Architecture> here,
    // so the "no target, print the program" case is a separate flag.
    bool emitTarget = false;
    Architecture target = Architecture::Python;
    std::optional<int> x86StateSnapshotFd;
    std::optional<int> armStateSnapshotFd;
    std::string sourceFile;
    std::string outputFile;

    for (int i = 1; i < argc; ++i) {
        std::string arg = argv[i];
        if (arg == "--help" || arg == "-h") {
            printUsage_(argv[0]);
            return 0;
        }
        if (arg == "--emit" || arg == "-e") {
            if (i + 1 >= argc) {
                printUsage_(argv[0]);
                return 1;
            }
            const std::string next = argv[++i];
            if (next == "print") {
                emitTarget = false;
                continue;
            }
            const auto parsedTarget = parseArchitecture_(next);
            if (!parsedTarget.has_value()) {
                std::cerr << "Unsupported target: " << next << '\n';
                printUsage_(argv[0]);
                return 1;
            }
            emitTarget = true;
            target = *parsedTarget;
            continue;
        }
        if (arg == "--output" || arg == "-o") {
            if (i + 1 >= argc) {
                printUsage_(argv[0]);
                return 1;
            }
            outputFile = argv[++i];
            continue;
        }
        if (arg == "--x86-state-fd") {
            if (i + 1 >= argc) {
                std::cerr << "--x86-state-fd requires a non-negative file descriptor\n";
                return 1;
            }
            const std::string value = argv[++i];
            std::size_t parsedChars = 0;
            long long fd = -1;
            try {
                fd = std::stoll(value, &parsedChars, 10);
            } catch (const std::exception&) {
                parsedChars = 0;
            }
            if (parsedChars != value.size() || fd < 3 || fd > INT32_MAX) {
                std::cerr << "Invalid x86 state snapshot file descriptor: " << value << '\n';
                return 1;
            }
            x86StateSnapshotFd = static_cast<int>(fd);
            continue;
        }
        if (arg == "--arm-state-fd") {
            if (i + 1 >= argc) {
                std::cerr << "--arm-state-fd requires a non-negative file descriptor\n";
                return 1;
            }
            const std::string value = argv[++i];
            std::size_t parsedChars = 0;
            long long fd = -1;
            try {
                fd = std::stoll(value, &parsedChars, 10);
            } catch (const std::exception&) {
                parsedChars = 0;
            }
            if (parsedChars != value.size() || fd < 3 || fd > INT32_MAX) {
                std::cerr << "Invalid ARM state snapshot file descriptor: " << value << '\n';
                return 1;
            }
            armStateSnapshotFd = static_cast<int>(fd);
            continue;
        }
        if (arg.rfind("--emit=", 0) == 0) {
            const std::string next = arg.substr(7);
            if (next == "print") {
                emitTarget = false;
                continue;
            }
            const auto parsedTarget = parseArchitecture_(next);
            if (!parsedTarget.has_value()) {
                std::cerr << "Unsupported target: " << next << '\n';
                printUsage_(argv[0]);
                return 1;
            }
            emitTarget = true;
            target = *parsedTarget;
            continue;
        }
        if (sourceFile.empty()) {
            sourceFile = arg;
            continue;
        }

        std::cerr << "Unexpected argument: " << arg << '\n';
        printUsage_(argv[0]);
        return 1;
    }

    if (sourceFile.empty()) {
        printUsage_(argv[0]);
        return 1;
    }
    if (!outputFile.empty() && !emitTarget) {
        std::cerr << "--output is only supported with --emit python, x86, or arm\n";
        return 1;
    }
    if (x86StateSnapshotFd && (!emitTarget || target != Architecture::X86)) {
        std::cerr << "--x86-state-fd is only supported with --emit x86\n";
        return 1;
    }
    if (armStateSnapshotFd && (!emitTarget || target != Architecture::ARM)) {
        std::cerr << "--arm-state-fd is only supported with --emit arm\n";
        return 1;
    }

    try {
        Parser parser(sourceFile);
        const Program program = parser.parse();

        if (emitTarget) {
            const auto emitter = createEmitter(target, x86StateSnapshotFd, armStateSnapshotFd);
            const auto output = emitter->emit(program);
            std::filesystem::path defaultOutputPath(sourceFile);
            defaultOutputPath.replace_extension(target == Architecture::Python ? ".py" : ".out");
            const std::filesystem::path outputPath = outputFile.empty()
                ? defaultOutputPath : std::filesystem::path(outputFile);
            if (std::filesystem::absolute(outputPath).lexically_normal() ==
                std::filesystem::absolute(sourceFile).lexically_normal()) {
                throw std::runtime_error("Output file must not overwrite the source file");
            }

            std::ofstream file(outputPath, std::ios::binary);
            if (!file.is_open()) {
                throw std::runtime_error("Could not open output file: " + outputPath.string());
            }
            file.write(reinterpret_cast<const char*>(output.data()),
                       static_cast<std::streamsize>(output.size()));
            if (!file) {
                throw std::runtime_error("Could not write output file: " + outputPath.string());
            }
            file.close();
            if (!file) {
                throw std::runtime_error("Could not close output file: " + outputPath.string());
            }
            if (target == Architecture::X86 || target == Architecture::ARM) {
                std::error_code permissionError;
                std::filesystem::permissions(outputPath,
                    std::filesystem::perms::owner_read | std::filesystem::perms::owner_write |
                    std::filesystem::perms::owner_exec | std::filesystem::perms::group_read |
                    std::filesystem::perms::group_exec | std::filesystem::perms::others_read |
                    std::filesystem::perms::others_exec,
                    std::filesystem::perm_options::replace, permissionError);
                if (permissionError) {
                    throw std::runtime_error("Could not make executable file executable: " +
                                             permissionError.message());
                }
                std::cerr << (target == Architecture::X86
                    ? "Wrote x86-64 Linux executable: "
                    : "Wrote AArch64 Linux executable: ")
                          << outputPath.string() << '\n';
                return 0;
            }
            std::cerr << "Wrote Python emulator: " << outputPath.string() << '\n';
            return 0;
        }

        printProgram(program, std::cout);
    } catch (const std::exception& error) {
        std::cerr << "Compiler error: " << error.what() << '\n';
        return 1;
    }

    return 0;
}