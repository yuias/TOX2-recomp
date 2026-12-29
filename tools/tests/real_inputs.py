"""The real executable that some tests read, named by TOX2_EBOOT_ELF."""

import hashlib
import os
from pathlib import Path

from ps3recomp import info

# The figures that the tests expect of the real executable were measured on this release.
MEASURED_TITLE_ID = "BLJS10188"


def measured_eboot() -> str | None:
    """TOX2_EBOOT_ELF when it names the release the expected figures belong to, else None."""
    path = os.environ.get("TOX2_EBOOT_ELF")
    if not path or not Path(path).is_file():
        return None
    title_id = info.find_title_id(info.load_config(info.DEFAULT_CONFIG),
                                  hashlib.sha256(Path(path).read_bytes()).hexdigest())
    return path if title_id == MEASURED_TITLE_ID else None
