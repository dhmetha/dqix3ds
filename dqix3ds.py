"""Entry point: python dqix3ds.py <command> ... (see `python dqix3ds.py -h`)."""

import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent / "tools"))

from dqix3ds.__main__ import main  # noqa: E402

sys.exit(main())
