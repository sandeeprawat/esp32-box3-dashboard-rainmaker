"""Use aioairctrl's shared protocol setting, never user or device credentials."""

import json
import sys
from pathlib import Path

from aioairctrl.coap.encryption import EncryptionContext


prefix = EncryptionContext.SECRET_KEY
if not prefix or not prefix.isascii() or not prefix.isprintable():
    raise ValueError("Unsupported aioairctrl protocol setting")
Path(sys.argv[1]).write_text(
    f"static const char philips_prefix[] = {json.dumps(prefix)};\n", encoding="ascii"
)
