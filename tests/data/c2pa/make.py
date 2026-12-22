#!/usr/bin/env python3
# Copyright (C) 2026 longtimeno-c
# SPDX-License-Identifier: GPL-3.0-or-later
"""Makes the signed fixtures for mv_tests "[c2pa-verify]" (#605).

Needs the `cryptography` package. Run from the repo root:
  python3 tests/data/c2pa/make.py tests/data/seeds/jpeg/baseline.jpg tests/data/seeds/png/rgba8.png
The private keys are made here and thrown away, so every run gives new files that only these tests
trust:
  signed_es256.jpg  P-256 leaf, through an intermediate, under root.der
  signed_ps256.png  RSA leaf straight under root.der
  root.der          the test trust anchor (P-384)
  other_root.der    an anchor that signed neither
  not_a_ca.der      an anchor that is no authority
Not made here: truepic_leaf.der and truepic_ca.der are the public signing chain ChatGPT's
images carried in 2025 (OpenAI's leaf, issued by Truepic's WebClaimSigningCA under
"Truepic Root" on the interim list), taken from such an image's credentials.
The other PNGs are named for what is unusual about them; the tests say what each
must come to.
"""
import datetime
import hashlib
import struct
import sys
import zlib
from pathlib import Path

from cryptography import x509
from cryptography.hazmat.primitives import hashes, serialization
from cryptography.hazmat.primitives.asymmetric import ec, padding, rsa, utils
from cryptography.x509.oid import ExtendedKeyUsageOID, NameOID

OUT = Path(__file__).resolve().parent
SEEDS = OUT.parent / "seeds"


def head(major, n):
    if n < 24:
        return bytes([major << 5 | n])
    for info, size in ((24, 1), (25, 2), (26, 4), (27, 8)):
        if n < 1 << (8 * size):
            return bytes([major << 5 | info]) + n.to_bytes(size, "big")
    raise ValueError(n)


def cbor(v):
    if v is None:
        return b"\xf6"
    if isinstance(v, int):
        return head(0, v) if v >= 0 else head(1, -1 - v)
    if isinstance(v, bytes):
        return head(2, len(v)) + v
    if isinstance(v, str):
        return head(3, len(v.encode())) + v.encode()
    if isinstance(v, list):
        return head(4, len(v)) + b"".join(map(cbor, v))
    return head(5, len(v)) + b"".join(cbor(k) + cbor(x) for k, x in v.items())


def box(kind, payload):
    return struct.pack(">I", len(payload) + 8) + kind + payload


def superbox(label, *children):
    return box(b"jumb", box(b"jumd", b"\x11" * 16 + b"\x03" + label.encode() + b"\0") + b"".join(children))


def name(cn, org):
    return x509.Name([x509.NameAttribute(NameOID.ORGANIZATION_NAME, org), x509.NameAttribute(NameOID.COMMON_NAME, cn)])


def certificate(subject, key, issuer, issuer_key, ca, *extra):
    b = (
        x509.CertificateBuilder()
        .subject_name(subject)
        .issuer_name(issuer)
        .public_key(key.public_key())
        .serial_number(x509.random_serial_number())
        .not_valid_before(datetime.datetime(2026, 1, 1))
        .not_valid_after(datetime.datetime(2046, 1, 1))
        .add_extension(x509.BasicConstraints(ca=ca, path_length=None), critical=True)
    )
    for e in extra:
        b = b.add_extension(e, critical=True)
    if not ca:
        b = b.add_extension(x509.ExtendedKeyUsage([ExtendedKeyUsageOID.EMAIL_PROTECTION]), critical=False)
    return b.sign(issuer_key, hashes.SHA384()).public_bytes(serialization.Encoding.DER)


def sign(key, message):
    if isinstance(key, rsa.RSAPrivateKey):
        return key.sign(message, padding.PSS(padding.MGF1(hashes.SHA256()), 32), hashes.SHA256())
    r, s = utils.decode_dss_signature(key.sign(message, ec.ECDSA(hashes.SHA256())))
    return r.to_bytes(32, "big") + s.to_bytes(32, "big")


def ingredient():
    """An earlier manifest, and the assertion that names it by hash."""
    earlier = superbox("urn:uuid:earlier", superbox("c2pa.assertions", superbox("c2pa.actions", box(
        b"cbor", cbor({"actions": [{"action": "c2pa.opened", "softwareAgent": "Earlier tool"}]})))))
    return earlier, superbox("c2pa.ingredient.v3", box(b"cbor", cbor({
        "relationship": "parentOf",
        "activeManifest": {"url": "self#jumbf=/c2pa/urn:uuid:earlier", "hash": hashlib.sha256(earlier[8:]).digest()}})))


def timestamp(when):
    """As much of an RFC 3161 token as the reader looks at: its genTime."""
    t = b"\x18" + bytes([len(when)]) + when
    return {"tstTokens": [{"val": b"\x30" + bytes([len(t)]) + t}]}


def plain(label, value):
    return label, superbox(label, box(b"cbor", cbor(value)))


def store(key, chain, digest, start, length, more=(), before=(), repeat=0, loose=None, chain_is_loose=False):
    earlier, made_from = ingredient()
    actions = superbox("c2pa.actions", box(b"cbor", cbor({"actions": [{
        "action": "c2pa.created", "softwareAgent": "Fixture",
        "digitalSourceType": "http://cv.iptc.org/newscodes/digitalsourcetype/trainedAlgorithmicMedia"}]})))
    data = superbox("c2pa.hash.data", box(b"cbor", cbor({
        "exclusions": [{"start": start, "length": length}], "alg": "sha256", "hash": digest, "pad": b"\0" * 8})))
    listed = [("c2pa.actions", actions), ("c2pa.ingredient.v3", made_from), *more, ("c2pa.hash.data", data)]
    refs = [{"url": f"self#jumbf=c2pa.assertions/{n}", "hash": hashlib.sha256(a[8:]).digest()} for n, a in listed]
    refs += refs[:1] * repeat
    claim = cbor({"alg": "sha256", "claim_generator": "Fixture/1.0", "assertions": refs,
                  "signature": "self#jumbf=c2pa.signature"})
    x5chain = {33: chain if len(chain) > 1 else chain[0]}
    algorithm = {1: -37 if isinstance(key, rsa.RSAPrivateKey) else -7}
    protected = cbor(algorithm if chain_is_loose else algorithm | x5chain)
    signature = sign(key, cbor(["Signature1", protected, b"", claim]))
    cose = b"\xd2" + cbor([protected, (loose or {}) | (x5chain if chain_is_loose else {}), None, signature])
    return superbox("c2pa", *before, earlier, superbox("urn:uuid:fixture", superbox("c2pa.assertions", *(a for _, a in listed)),
                                     superbox("c2pa.claim", box(b"cbor", claim)),
                                     superbox("c2pa.signature", box(b"cbor", cose))))


def jpeg_carrier(s):
    body = b"JP" + struct.pack(">HI", 1, 1) + s
    assert len(body) + 2 < 65536
    return b"\xff\xeb" + struct.pack(">H", len(body) + 2) + body


def png_carrier(s):
    return struct.pack(">I", len(s)) + b"caBX" + s + struct.pack(">I", zlib.crc32(b"caBX" + s))


def embed(image, at, carrier, key, chain, **how):
    digest = hashlib.sha256(image).digest()
    length = 0
    while True:  # the store records its own carrier's length
        made = carrier(store(key, chain, digest, at, length, **how))
        if len(made) == length:
            return image[:at] + made + image[at:]
        length = len(made)


def main():
    root_key, other_key = ec.generate_private_key(ec.SECP384R1()), ec.generate_private_key(ec.SECP384R1())
    mid_key, leaf_key = ec.generate_private_key(ec.SECP256R1()), ec.generate_private_key(ec.SECP256R1())
    rsa_key = rsa.generate_private_key(65537, 2048)
    root, other, mid = name("Test Root", "Test Trust"), name("Other Root", "Other Trust"), name("Test CA", "Test Trust")
    root_der = certificate(root, root_key, root, root_key, True)
    mid_der = certificate(mid, mid_key, root, root_key, True)
    leaf = certificate(name("Claim Signer", "Example Signer"), leaf_key, mid, mid_key, False)
    rsa_leaf = certificate(name("RSA Signer", "Example RSA"), rsa_key, root, root_key, False)
    (OUT / "root.der").write_bytes(root_der)
    (OUT / "other_root.der").write_bytes(certificate(other, other_key, other, other_key, True))
    (OUT / "signed_es256.jpg").write_bytes(
        embed(Path(sys.argv[1]).read_bytes(), 2, jpeg_carrier, leaf_key, [leaf, mid_der]))
    (OUT / "signed_ps256.png").write_bytes(
        embed(Path(sys.argv[2]).read_bytes(), 33, png_carrier, rsa_key, [rsa_leaf]))
    unusual(Path(sys.argv[2]).read_bytes(), leaf_key, leaf, mid_der)
    # Issuers that may not issue, and certificates with rules of their own.
    png, own = Path(sys.argv[2]).read_bytes(), name("Not A CA", "Leaf")
    (OUT / "not_a_ca.der").write_bytes(certificate(own, other_key, own, other_key, False))
    usage = x509.KeyUsage(False, True, False, False, False, False, False, False, False)
    odd = x509.UnrecognizedExtension(x509.ObjectIdentifier("1.3.6.1.4.1.99999.1"), b"\x05\x00")
    who = name("Claim Signer", "Example Signer")
    for file, issuer, issuer_key, extra in (("signed_by_leaf", own, other_key, ()),
                                            ("critical_extension", root, root_key, (odd,)),
                                            ("no_digital_signature", root, root_key, (usage,))):
        cert = certificate(who, leaf_key, issuer, issuer_key, False, *extra)
        (OUT / f"{file}.png").write_bytes(embed(png, 33, png_carrier, leaf_key, [cert]))


def unusual(png, key, leaf, mid_der):
    """Honest files at the edges, and one attacked where no signature looks."""
    chain = [leaf, mid_der]
    when = {"sigTst": timestamp(b"20260601120000Z")}
    padded = embed(png, 33, png_carrier, key, chain, loose=when | {"pad": b"\0" * 2000})
    (OUT / "unsigned_header.png").write_bytes(padded)
    # The same signature with the unsigned pad taken out, and a second store in the room.
    room = len(padded) - len(png)
    first = padded[33 + 8:33 + room - 4]
    pad = cbor("pad") + cbor(b"\0" * 2000)
    at = first.index(pad)
    small = shrink(first, at, len(pad))
    body = len(png_carrier(small))
    n = 0
    while True:
        fake = png_carrier(superbox("c2pa", superbox("urn:uuid:fake", superbox("c2pa.assertions", superbox(
            "c2pa.actions", box(b"cbor", cbor({"actions": [{"action": "c2pa.created", "digitalSourceType": "other"}]})))),
            superbox("c2pa.claim", box(b"cbor", cbor({"claim_generator": "Another tool", "z": b"\0" * n}))))))
        if body + len(fake) == room:
            break
        n += room - body - len(fake)
    (OUT / "two_stores.png").write_bytes(png[:33] + png_carrier(small) + fake + png[33:])
    (OUT / "loose_chain.png").write_bytes(embed(png, 33, png_carrier, key, chain, chain_is_loose=True))
    many = [superbox(f"urn:uuid:{i}", superbox("c2pa.assertions")) for i in range(70)]
    (OUT / "many_manifests.png").write_bytes(embed(png, 33, png_carrier, key, chain, before=many))
    (OUT / "many_assertions.png").write_bytes(
        embed(png, 33, png_carrier, key, chain, more=[plain(f"a.b__{i}", i) for i in range(520)]))
    (OUT / "long_label.png").write_bytes(embed(png, 33, png_carrier, key, chain, more=[plain("com.example." + "x" * 130, 1)]))
    (OUT / "repeated_reference.png").write_bytes(embed(png, 33, png_carrier, key, chain, repeat=1))


def shrink(store_bytes, at, n):
    """Cuts n bytes at `at`, correcting the length of every box around them and the header map's count."""
    out = bytearray(store_bytes)

    def fix(start, end):
        while start < end:
            size = struct.unpack(">I", out[start:start + 4])[0]
            if start < at < start + size:
                out[start:start + 4] = struct.pack(">I", size - n)
                if out[start + 4:start + 8] == b"jumb":
                    fix(start + 8, start + size)
                return
            start += size

    fix(0, len(out))
    count = out.rindex(cbor("sigTst"), 0, at) - 1
    out[count] -= 1  # {"sigTst", "pad"} loses one
    del out[at:at + n]
    return bytes(out)


if __name__ == "__main__":
    main()
