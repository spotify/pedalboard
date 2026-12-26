import subprocess
import sys

import pytest

SCRIPT = """
import ctypes
libc = ctypes.CDLL(None)
libc.srand(1)
expected = [libc.rand() for _ in range(4)]
libc.srand(1)
import pedalboard
assert [libc.rand() for _ in range(4)] == expected
"""


@pytest.mark.skipif(sys.platform != "linux", reason="Loads the C library the Linux way.")
def test_import_leaves_c_random_numbers_alone():
    subprocess.run([sys.executable, "-c", SCRIPT], check=True)
