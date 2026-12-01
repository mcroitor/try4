"""Process tests for the create-book opening-book generator."""
import argparse
from pathlib import Path
import subprocess
import tempfile
import unittest


TOOL = None
SOURCE = None


def run_tool(*args, timeout=30):
    return subprocess.run(
        [str(TOOL), *map(str, args)],
        capture_output=True,
        text=True,
        encoding="utf-8",
        timeout=timeout,
    )


def parse_book(text):
    lines = []
    for raw in text.splitlines():
        if not raw or raw.startswith("#"):
            continue
        name, moves = raw.split("\t")
        lines.append((name, moves.split(" ")))
    return lines


class CreateBookTests(unittest.TestCase):
    def write_pgn(self, directory, text, name="input.pgn"):
        path = Path(directory) / name
        path.write_text(text, encoding="utf-8")
        return path

    def test_longest_repeated_prefix_is_written_once(self):
        pgn = """\
[Event "A"]
[ECO "C20"]

1. e4 {book comment} e5 (1... c5 2. Nf3) 2. Nf3 Nc6 3. Bb5 $1 a6
4. Ba4 Nf6 5. O-O Be7 *

[Event "B"]
[ECO "C60"]

1.e4 e5 2.Nf3 Nc6 3.Bb5 Nf6 4.d3 Bc5 *

[Event "C"]
[ECO "C50"]

1. e4 e5 2. Nf3 Nc6 3. Bc4 Bc5 *
"""
        with tempfile.TemporaryDirectory() as directory:
            source = self.write_pgn(directory, pgn)
            result = run_tool(source)
            self.assertEqual(result.returncode, 0, result.stderr)
            self.assertEqual(
                parse_book(result.stdout),
                [("C20", ["e2e4", "e7e5", "g1f3", "b8c6", "f1b5"])],
            )

            output = Path(directory) / "result.txt"
            result = run_tool(source, output)
            self.assertEqual(result.returncode, 0, result.stderr)
            self.assertEqual(result.stdout, "")
            self.assertEqual(output.read_text(encoding="utf-8"),
                             "C20\te2e4 e7e5 g1f3 b8c6 f1b5\n")

    def test_unique_openings_produce_empty_book(self):
        pgn = """\
[Event "A"]
[ECO "C20"]

1. e4 e5 2. Nf3 *

[Event "B"]
[ECO "D06"]

1. d4 d5 2. c4 *
"""
        with tempfile.TemporaryDirectory() as directory:
            result = run_tool(self.write_pgn(directory, pgn))
            self.assertEqual(result.returncode, 0, result.stderr)
            self.assertEqual(result.stdout, "")

    def test_pawn_b_file_capture_is_parsed(self):
        pgn = """\
[Event "A"]
[ECO "D30"]

1. d4 d5 2. c4 Nf6 3. Nc3 e6 4. Nf3 Bb4 5. e3 O-O 6. Bd3 c5 7. O-O Nc6
8. a3 Bxc3 9. bxc3 dxc4 *

[Event "B"]
[ECO "D30"]

1. d4 d5 2. c4 Nf6 3. Nc3 e6 4. Nf3 Bb4 5. e3 O-O 6. Bd3 c5 7. O-O Nc6
8. a3 Bxc3 9. bxc3 cxd4 *
"""
        with tempfile.TemporaryDirectory() as directory:
            result = run_tool(self.write_pgn(directory, pgn))
            self.assertEqual(result.returncode, 0, result.stderr)
            book = parse_book(result.stdout)
            self.assertEqual(len(book), 1)
            self.assertEqual(book[0][0], "D30")
            self.assertEqual(len(book[0][1]), 17)
            self.assertEqual(book[0][1][-1], "b2c3")

    def test_nonstandard_variant_is_skipped(self):
        pgn = """\
[Event "Standard A"]
[ECO "C20"]

1. e4 e5 2. Nf3 Nc6 3. Bb5 *

[Event "Standard B"]
[ECO "C20"]

1. e4 e5 2. Nf3 Nc6 3. Bc4 *

[Event "Chess960"]
[Variant "Chess960"]
[FEN "bqnb1rkr/pppppppp/8/8/8/8/PPPPPPPP/BQNB1RKR w HFhf - 0 1"]

1. e4 e5 *
"""
        with tempfile.TemporaryDirectory() as directory:
            result = run_tool(self.write_pgn(directory, pgn))
            self.assertEqual(result.returncode, 0, result.stderr)
            self.assertEqual(
                parse_book(result.stdout),
                [("C20", ["e2e4", "e7e5", "g1f3", "b8c6"])],
            )
            self.assertIn("skipped 1 game", result.stderr)

    def test_repository_fixture(self):
        result = run_tool(SOURCE / "book" / "test.pgn")
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(
            parse_book(result.stdout),
            [
                ("A41", ["d2d4"]),
                ("A34", ["c2c4", "c7c5", "b1c3", "d7d6", "g1f3", "g8f6",
                         "d1b3", "b8c6", "d2d3"]),
            ],
        )

    def test_trailing_dos_eof_is_ignored(self):
        pgn = """\
[Event "A"]
[ECO "C20"]

1. e4 e5 2. Nf3 *

[Event "B"]
[ECO "C20"]

1. e4 e5 2. Nc3 *
"""
        with tempfile.TemporaryDirectory() as directory:
            source = self.write_pgn(directory, pgn + "\x1a")
            result = run_tool(source)
            self.assertEqual(result.returncode, 0, result.stderr)
            self.assertEqual(parse_book(result.stdout), [("C20", ["e2e4", "e7e5"])])

    def test_missing_eco_is_rejected(self):
        pgn = """\
[Event "No ECO"]

1. e4 e5 *
"""
        with tempfile.TemporaryDirectory() as directory:
            result = run_tool(self.write_pgn(directory, pgn))
            self.assertNotEqual(result.returncode, 0)
            self.assertIn("ECO", result.stderr)

    def test_illegal_opening_move_is_rejected(self):
        pgn = """\
[Event "Illegal"]
[ECO "A00"]

1. e5 *
"""
        with tempfile.TemporaryDirectory() as directory:
            result = run_tool(self.write_pgn(directory, pgn))
            self.assertNotEqual(result.returncode, 0)
            self.assertIn("illegal or unsupported SAN", result.stderr)

    def test_usage_requires_input(self):
        result = run_tool()
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("Usage: create-book", result.stderr)


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("--tool", required=True, type=Path)
    parser.add_argument("--source", required=True, type=Path)
    args = parser.parse_args()
    TOOL = args.tool.resolve()
    SOURCE = args.source.resolve()
    unittest.main(argv=[__file__], verbosity=2)
