import re
import subprocess
from pathlib import Path


def check_openssl(output_version, modules_dir):
    try:
        subprocess.check_output(['which', 'openssl'])
    except subprocess.CalledProcessError:
        return False

    if re.search('--tls-module', output_version):
        return any(Path(modules_dir).glob('*.tls.so'))

    return re.search('--openssl', output_version)
