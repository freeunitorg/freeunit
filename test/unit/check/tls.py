import re
import subprocess
from pathlib import Path


def tls_backend(output_version, modules_dir):
    """The TLS library that unitd uses: "rustls" or "openssl"."""
    if re.search('--tls-module', output_version):
        rustls = any(Path(modules_dir).glob('rustls*.tls.so'))
    else:
        rustls = re.search('--rustls', output_version)

    return 'rustls' if rustls else 'openssl'


# The name is the one in "prerequisites" of the tests.  It stands for "TLS
# works, and the openssl command is there", whatever library unitd uses.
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

    return re.search('--(openssl|rustls)', output_version)
