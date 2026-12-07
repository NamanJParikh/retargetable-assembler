"""Snapshot-test the parsed SimpleASM program and exercise parser rejections."""
from pathlib import Path
import subprocess
import tempfile
import unittest


FIXTURE_DIR = Path(__file__).resolve().parent / "parser"
COMPILER = Path(__file__).resolve().parents[1] / "compile"
SOURCES = sorted(FIXTURE_DIR.glob("*.sasm"))

INVALID_SOURCES = {
    "content_before_section": (
        "LI R0, d1\n",
        "Expected .DATA or .CODE before:",
    ),
    "data_entry_without_value": (
        ".DATA\nVALUE\n",
        "Malformed .DATA entry:",
    ),
    "invalid_immediate_prefix": (
        ".DATA\nVALUE q1\n",
        "Invalid immediate prefix:",
    ),
    "invalid_register": (
        ".CODE\nLI R16, d1\n",
        "Invalid register identifier:",
    ),
    "register_with_leading_zero": (
        ".CODE\nLI R01, d1\n",
        "Invalid register identifier:",
    ),
    "register_with_sign": (
        ".CODE\nLI R+1, d1\n",
        "Invalid register identifier:",
    ),
    "decimal_suffix": (
        ".DATA\nVALUE d12junk\n",
        "Invalid numeric immediate:",
    ),
    "binary_suffix": (
        ".DATA\nVALUE b102\n",
        "Invalid numeric immediate:",
    ),
    "hex_suffix": (
        ".DATA\nVALUE x2ag\n",
        "Invalid numeric immediate:",
    ),
    "lowercase_data_label": (
        ".DATA\nvalue d1\n",
        "Invalid label:",
    ),
    "malformed_data_label": (
        ".DATA\nBAD-LABEL d1\n",
        "Invalid label:",
    ),
    "lowercase_code_label": (
        ".CODE\nentry LI R0, d1\n",
        "Invalid label:",
    ),
    "malformed_code_label": (
        ".CODE\nBAD-LABEL LI R0, d1\n",
        "Invalid label:",
    ),
    "unknown_opcode": (
        ".CODE\nUNKNOWN\n",
        "Unknown instruction opcode:",
    ),
    "duplicate_label": (
        ".DATA\nVALUE d1\n.CODE\nVALUE EXIT\n",
        "Duplicate label:",
    ),
    "def_requires_immediate": (
        ".CODE\nDEF R0\n",
        "DEF requires exactly one immediate value:",
    ),
    "text_address_displacement": (
        ".CODE\nLA R0, [R1 + t'x']\n",
        "Address displacement must be numeric:",
    ),
    "unknown_data_label": (
        ".CODE\nLA R0, MISSING\n",
        "Unknown data label in address:",
    ),
    "unknown_code_label": (
        ".CODE\nBRU MISSING\n",
        "Unknown code label:",
    ),
    "invalid_operand_type": (
        ".CODE\nADD R0, d1\n",
        "ADD operand 2 must be a register",
    ),
    "invalid_operand_count": (
        ".CODE\nEXIT d1\n",
        "EXIT requires 0 operands",
    ),
    "too_many_operands": (".CODE\nLI R0, d1, d2\n", "LI requires 2 operands"),
    "too_few_operands": (".CODE\nADD R0\n", "ADD requires 2 operands"),
    "branch_without_label": (".CODE\nBRU\n", "BRU requires 1 operands"),
    "conditional_branch_without_code": (".CODE\nBRC X\nX EXIT\n", "BRC requires 2 operands"),
    "unterminated_text": (".DATA\nA t'abc\n", "Text immediate must be enclosed in single quotes"),
    "label_without_instruction": (".CODE\nLONELY\n", "Unknown instruction opcode:"),
    "lowercase_opcode": (".CODE\nli R0, d1\n", "Unknown instruction opcode:"),
    "lowercase_section": (".code\nEXIT\n", "Expected .DATA or .CODE before:"),
    "label_starting_with_digit": (".DATA\n1ABC d1\n", "Invalid label:"),
    "missing_operand_comma": (".CODE\nLI R0 d1\n", "Invalid register identifier:"),
    "data_entry_with_two_values": (".DATA\nA d1 d2\n", "Invalid numeric immediate:"),
    "decimal_above_64_bits": (
        ".CODE\nLI R0, d18446744073709551616\n",
        "Numeric immediate is out of range:",
    ),
    "decimal_below_signed_64_bits": (
        ".CODE\nLI R0, d-9223372036854775809\n",
        "Numeric immediate is out of range:",
    ),
    "hex_above_64_bits": (".CODE\nLI R0, x10000000000000000\n", "Numeric immediate is out of range:"),
    "binary_above_64_bits": (
        ".CODE\nLI R0, b1" + "0" * 64 + "\n",
        "Numeric immediate is out of range:",
    ),
    "c_style_hex_prefix": (".CODE\nLI R0, x0x1F\n", "Invalid numeric immediate:"),
    "space_inside_number": (".CODE\nLI R0, d1 2\n", "Invalid numeric immediate:"),
    "invalid_hex_digit": (".CODE\nLI R0, xG\n", "Invalid numeric immediate:"),
    "invalid_binary_digit": (".CODE\nLI R0, b2\n", "Invalid numeric immediate:"),
    "malformed_address": (".CODE\nLA R0, [R1 + d4\n", "Malformed address:"),
    "text_immediate_for_li": (".CODE\nLI R0, t'a'\n", "LI operand 2 must be a numeric immediate"),
    "text_immediate_for_wrte": (".CODE\nWRTE t'hi'\n", "WRTE operand 1 must be an address"),
    "register_shift_amount": (".CODE\nLSH R0, R1\n", "LSH operand 2 must be a numeric immediate"),
    "register_addi_operand": (".CODE\nADDI R0, R1\n", "ADDI operand 2 must be a numeric immediate"),
    "register_memory_width": (
        ".CODE\nLMU R0, [R1], R2\n",
        "LMU operand 3 must be a numeric immediate",
    ),
    "immediate_store_source": (".CODE\nST d1, [R0], d1\n", "ST operand 1 must be a register"),
    "immediate_compare_operand": (".CODE\nCMP R0, d1\n", "CMP operand 2 must be a register"),
    "condition_code_out_of_range": (".CODE\nX BRC X, 100\n", "BRC operand 2 must be a condition code"),
    "duplicate_code_label": (".CODE\nX LI R0, d1\nX LI R0, d1\n", "Duplicate label:"),
    "duplicate_def_and_code_label": (".CODE\nX DEF d1\nX EXIT\n", "Duplicate label:"),
    "code_label_as_la_address": (".CODE\nX LA R0, X\n", "Unknown data label in address:"),
    "code_label_as_load_address": (".CODE\nX LMU R0, X, d1\n", "Unknown data label in address:"),
    "code_label_as_store_address": (".CODE\nX ST R0, X + d1, d1\n", "Unknown data label in address:"),
    "code_label_as_text_address": (".CODE\nX WRTE X\n", "Unknown data label in address:"),
    "branch_to_def_label": (".CODE\nX DEF d1\nBRU X\n", "Unknown code label:"),
    "branch_to_data_label": (".DATA\nA d1\n.CODE\nBRU A\n", "Unknown code label:"),
}


class ParserTests(unittest.TestCase):
    def test_compiler_available(self):
        self.assertTrue(COMPILER.is_file(), "Build SimpleASM/compile before running this harness")

    def test_valid_fixtures_match_parsed_program(self):
        self.assertTrue(SOURCES, "No parser .sasm fixtures found")
        for source in SOURCES:
            with self.subTest(fixture=source.name):
                expected = source.with_suffix(".expected.txt")
                self.assertTrue(expected.is_file(), f"Missing parsed-program snapshot: {expected.name}")
                result = subprocess.run(
                    [str(COMPILER), "--emit", "print", str(source)],
                    capture_output=True,
                    text=True,
                    timeout=5,
                    check=False,
                )
                self.assertEqual(
                    result.returncode,
                    0,
                    f"Parser/compiler rejected {source.name}:\n{result.stderr}",
                )
                self.assertEqual(result.stderr, "", f"Unexpected diagnostics for {source.name}")
                self.assertEqual(result.stdout, expected.read_text(), f"Parsed program differs for {source.name}")

    def test_invalid_sources_are_rejected(self):
        with tempfile.TemporaryDirectory(prefix="simpleasm-parser-") as temp_dir:
            for name, (source_text, expected_error) in INVALID_SOURCES.items():
                with self.subTest(source=name):
                    source = Path(temp_dir) / f"{name}.sasm"
                    source.write_text(source_text)
                    result = subprocess.run(
                        [str(COMPILER), "--emit", "print", str(source)],
                        capture_output=True,
                        text=True,
                        timeout=5,
                        check=False,
                    )
                    self.assertNotEqual(result.returncode, 0, f"Parser accepted invalid source {name}")
                    self.assertEqual(result.stdout, "", f"Invalid source {name} produced parsed output")
                    self.assertIn(expected_error, result.stderr, f"Unexpected parser error for {name}")


if __name__ == "__main__":
    unittest.main()
