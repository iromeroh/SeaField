"""Kept for old instructions: same as `tools/mod.py install` (see mod.py)."""
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import mod  # noqa: E402

if __name__ == '__main__':
    sys.argv = [sys.argv[0], 'install'] + sys.argv[1:]
    mod.main()
