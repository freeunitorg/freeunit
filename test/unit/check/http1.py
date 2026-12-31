import re
import subprocess
import sys
from pathlib import Path


def check_http1(unitd, modules_dir):
    """Stop early: without the module every test would fail on its listener."""
    version = subprocess.check_output(
        [unitd, '--version'], stderr=subprocess.STDOUT
    ).decode()

    if re.search('--http1-module', version) and not any(
        Path(modules_dir).glob('http1*.proto.so')
    ):
        sys.exit(
            'unitd is configured with --http1-module, but the module is not '
            'built: run "./configure http1" and "make"'
        )
