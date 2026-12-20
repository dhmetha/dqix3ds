"""Double-click to open the window (Windows: without a console; elsewhere: python3 dqix3ds_gui.pyw)."""

import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent / "tools"))

from dqix3ds.gui import main  # noqa: E402

sys.exit(main())
