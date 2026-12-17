#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
# SPDX-FileCopyrightText: 2026 Allan & Contributors
"""Offline decryptor for ReefOS .reefos encrypted configuration backups.

Envelope format (REEFOS01):
  bytes  0..7    ASCII magic "REEFOS01"
  bytes  8..23   16-byte random salt (PBKDF2-HMAC-SHA256, 200,000 iterations)
  bytes 24..35   12-byte random IV / nonce
  bytes 36..end  AES-256-GCM ciphertext + 16-byte authentication tag

Usage:
  python3 tools/decrypt-backup.py backup.reefos backup.tar.gz
  tar -tzf backup.tar.gz
"""

import argparse
import getpass
import hashlib
import sys
from pathlib import Path

try:
    from cryptography.hazmat.primitives.ciphers.aead import AESGCM
except ImportError:
    sys.stderr.write(
        "Missing dependency: install 'cryptography' (e.g. pip install cryptography "
        "or apt install python3-cryptography).\n"
    )
    sys.exit(2)

MAGIC = b"REEFOS01"
SALT_LEN = 16
IV_LEN = 12
TAG_LEN = 16
HEADER_LEN = len(MAGIC) + SALT_LEN + IV_LEN
PBKDF2_ITER = 200_000


def decrypt_bytes(data: bytes, passphrase: str) -> bytes:
    if len(data) < HEADER_LEN + TAG_LEN or data[: len(MAGIC)] != MAGIC:
        raise ValueError("Input file is not a valid REEFOS01 encrypted backup.")
    salt = data[len(MAGIC) : len(MAGIC) + SALT_LEN]
    iv = data[len(MAGIC) + SALT_LEN : HEADER_LEN]
    cipher = data[HEADER_LEN:]
    key = hashlib.pbkdf2_hmac("sha256", passphrase.encode("utf-8"), salt, PBKDF2_ITER, dklen=32)
    return AESGCM(key).decrypt(iv, cipher, None)


def main() -> int:
    ap = argparse.ArgumentParser(description="Decrypt a ReefOS .reefos backup to .tar.gz.")
    ap.add_argument("input", type=Path, help="Encrypted .reefos backup file")
    ap.add_argument("output", type=Path, help="Output .tar.gz path")
    ap.add_argument("-p", "--passphrase", help="Backup passphrase (prompts securely if omitted)")
    args = ap.parse_args()

    data = args.input.read_bytes()
    pw = args.passphrase if args.passphrase is not None else getpass.getpass("Backup passphrase: ")
    try:
        plain = decrypt_bytes(data, pw)
    except Exception as exc:
        sys.stderr.write(f"Decryption failed (wrong passphrase or corrupted file): {exc}\n")
        return 1

    args.output.write_bytes(plain)
    print(f"Decrypted {len(data)} bytes -> {args.output} ({len(plain)} bytes)")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
