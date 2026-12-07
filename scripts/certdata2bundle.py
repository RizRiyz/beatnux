#!/usr/bin/env python3
"""Beatnux: the CA bundle (PEM) from Mozilla's certdata.txt.

  certdata2bundle.py certdata.txt > ca-certificates.crt

Takes the certificates whose trust object says CKA_TRUST_SERVER_AUTH is
CKT_NSS_TRUSTED_DELEGATOR (trusted to issue TLS server certificates).  One
with a server distrust-after date is left out altogether.  Certificates and
trust objects are matched by issuer and serial number.
"""
import base64
import sys
import textwrap


def objects(path):
    """certdata.txt -> a list of dicts: attribute -> value (bytes for octal, str otherwise)"""
    objs, cur, lines = [], None, open(path, encoding="utf-8").read().splitlines()
    i = 0
    while i < len(lines):
        line = lines[i].strip()
        i += 1
        if not line or line.startswith("#"):
            continue
        if line.startswith("CKA_CLASS"):
            cur = {}
            objs.append(cur)
        if cur is None or not line.startswith("CKA_"):
            continue
        parts = line.split(None, 2)
        name, kind = parts[0], parts[1]
        if kind == "MULTILINE_OCTAL":
            data = bytearray()
            while lines[i].strip() != "END":
                for byte in lines[i].strip().split("\\")[1:]:
                    data.append(int(byte, 8))
                i += 1
            i += 1
            cur[name] = bytes(data)
        else:
            cur[name] = parts[2] if len(parts) > 2 else ""
    return objs


def main():
    objs = objects(sys.argv[1])
    trusted, distrusted = set(), set()
    for o in objs:
        if o.get("CKA_CLASS") != "CKO_NSS_TRUST":
            continue
        key = (o.get("CKA_ISSUER"), o.get("CKA_SERIAL_NUMBER"))
        if o.get("CKA_TRUST_SERVER_AUTH") == "CKT_NSS_TRUSTED_DELEGATOR":
            trusted.add(key)
    n = 0
    for o in objs:
        if o.get("CKA_CLASS") != "CKO_CERTIFICATE":
            continue
        key = (o.get("CKA_ISSUER"), o.get("CKA_SERIAL_NUMBER"))
        if key not in trusted or isinstance(o.get("CKA_NSS_SERVER_DISTRUST_AFTER"), bytes):
            continue
        label = o.get("CKA_LABEL", "").strip('"')
        pem = "\n".join(textwrap.wrap(base64.b64encode(o["CKA_VALUE"]).decode(), 64))
        sys.stdout.write(f"# {label}\n-----BEGIN CERTIFICATE-----\n{pem}\n-----END CERTIFICATE-----\n")
        n += 1
    sys.stderr.write(f"{n} certificates\n")


if __name__ == "__main__":
    main()
