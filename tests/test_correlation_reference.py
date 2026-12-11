"""The committed exact correlations (tests/science/correlation_reference.hpp) are what their generator writes (#426)."""

from pathlib import Path
import subprocess
import sys
import unittest

GENERATOR = Path(__file__).resolve().parent / "science" / "correlation_reference.py"


class CorrelationReferenceTests(unittest.TestCase):
    def test_the_committed_header_is_up_to_date(self):
        result = subprocess.run([sys.executable, "-X", "utf8", str(GENERATOR), "--check"], capture_output=True, text=True,
                                encoding="utf-8", timeout=300, check=False)
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertIn("is up to date", result.stdout)


if __name__ == "__main__":
    unittest.main()
