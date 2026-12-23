#!/usr/bin/env python3
"""
Sign a firmware.bin for the board's update check (utils/FirmwareSig.h):
append an ECDSA P-256 signature over the SHA-256 of the file, then the
magic "GSSIG1v1" (72 bytes in all). GitHub Actions runs this on every
release with the private key from the GLIDESLOPE_SIGNING_KEY secret.

  GLIDESLOPE_SIGNING_KEY="$(cat key.pem)" python tools/sign_firmware.py firmware.bin

Needs the "cryptography" package.
"""
import os
import sys
from pathlib import Path

from cryptography.hazmat.primitives import hashes
from cryptography.hazmat.primitives.asymmetric import ec
from cryptography.hazmat.primitives.asymmetric.utils import decode_dss_signature
from cryptography.hazmat.primitives.serialization import load_pem_private_key

MAGIC = b'GSSIG1v1'


def main():
    if len(sys.argv) != 2:
        sys.exit('usage: sign_firmware.py <firmware.bin>')
    path = Path(sys.argv[1])
    pem = os.environ.get('GLIDESLOPE_SIGNING_KEY', '').encode()
    if not pem:
        sys.exit('GLIDESLOPE_SIGNING_KEY is not set')
    key = load_pem_private_key(pem, password=None)
    if not isinstance(key, ec.EllipticCurvePrivateKey) or not isinstance(key.curve, ec.SECP256R1):
        sys.exit('GLIDESLOPE_SIGNING_KEY must be an ECDSA P-256 (SECP256R1) private key')
    data = path.read_bytes()
    if data.endswith(MAGIC):
        sys.exit(f'{path} is already signed')
    r, s = decode_dss_signature(key.sign(data, ec.ECDSA(hashes.SHA256())))
    tmp = path.with_suffix(path.suffix + '.signed.tmp')
    tmp.write_bytes(data + r.to_bytes(32, 'big') + s.to_bytes(32, 'big') + MAGIC)
    os.replace(tmp, path)
    print(f'signed {path} ({len(data)} bytes + 72)')


if __name__ == '__main__':
    main()
