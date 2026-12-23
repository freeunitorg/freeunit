import re
import subprocess
from pathlib import Path


def check_openssl(output_version, modules_dir):
    try:
        subprocess.check_output(['which', 'openssl'])
    except subprocess.CalledProcessError:
        return False

    tls_module = re.search('--tls-module', output_version)

    if tls_module:
        # unitd loads none of several modules.
        if len(list(Path(modules_dir).glob('*.tls.so'))) != 1:
            return None

        # As below: conftest.py reads "available[0]" as the version.
        return tls_module

    return re.search('--openssl', output_version)
