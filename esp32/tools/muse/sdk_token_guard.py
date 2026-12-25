#!/usr/bin/env python3
# Copyright (c) Meta Platforms, Inc. and affiliates.
#
# Licensed under the Apache License, Version 2.0 (the "License");
# you may not use this file except in compliance with the License.
# You may obtain a copy of the License at
#
#     http://www.apache.org/licenses/LICENSE-2.0
#
# Unless required by applicable law or agreed to in writing, software
# distributed under the License is distributed on an "AS IS" BASIS,
# WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
# See the License for the specific language governing permissions and
# limitations under the License.

"""SDK-token fingerprint and pre-flash image verification (upstream #826's
two good ideas, kept on our in-tree build + out-of-tree token fragment).

The token lives in its own file outside the repository (AGENTS.md, Muse
Gadgets SDK token): ~/.config/muse-gadgets/sdkconfig.sdk_token, or
MUSE_SDK_TOKEN_FRAGMENT (empty = none). board.sh adds it last to
SDKCONFIG_DEFAULTS and masks it in build output. This helper never prints the
token itself, only its fingerprint (length + SHA-256 prefix, the same text as
the firmware's token_fp_text() and tools/redact.py's fingerprint()).

    tools/muse/sdk_token_guard.py fingerprint [--token-file F]
    tools/muse/sdk_token_guard.py image BUILD_DIR [--token-file F]
    tools/muse/sdk_token_guard.py self-test

fingerprint: what a build may say about the configured token. board.sh prints
it after configuring the token (fail-open: a print never fails the build).

image: the pre-flash gate (fail-closed). Verifies the built app image
(muse-gadget.bin, the only region that embeds CONFIG_GADGET_SDK_TOKEN) against
the configured token before board.sh flashes:
  - the build sdkconfig's token must equal the fragment's (a stale config
    means the image was not built from what is configured now);
  - a configured token must appear verbatim in the image (a stale or
    wrong-token image is refused);
  - with no token configured, the image must embed no mgst_ token at all.
A token-bearing image is a secret: never copy it into share/archive dirs.
Exit: 0 ok, 2 mismatch or check error (blocks the flash).

self-test: exercises the verification on synthetic images, no files needed.
"""

import argparse
import os
import re
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
from redact import fingerprint  # noqa: E402  (tools/redact.py, stdlib only)

# The same shape board.sh masks and cmake/validate_config.cmake accepts: the
# mgst_ prefix plus base64url characters. Firmware literals like "mgst_..."
# (app.c's console hint) or the 5-byte "mgst_" strncmp (identity.c) do not
# match, so a token-less image is not flagged by its own help text.
TOKEN_RE = re.compile(rb"mgst_[A-Za-z0-9_-]{6,}")
TOKEN_LINE = re.compile(r'^CONFIG_GADGET_SDK_TOKEN=(.*)$')


def resolve_token_file(explicit):
    """The fragment path board.sh would use. explicit (may be "") wins; else
    MUSE_SDK_TOKEN_FRAGMENT (empty = none); else the default. A missing file
    means no token. Returns "" for none."""
    if explicit is not None:
        path = explicit
    elif "MUSE_SDK_TOKEN_FRAGMENT" in os.environ:
        path = os.environ["MUSE_SDK_TOKEN_FRAGMENT"]
    else:
        path = os.path.join(os.path.expanduser("~"), ".config", "muse-gadgets",
                            "sdkconfig.sdk_token")
    if not path:
        return ""
    if ";" in path:
        raise ValueError(f"a ';' in {path} would split SDKCONFIG_DEFAULTS")
    if not os.path.isabs(path):
        path = os.path.join(os.getcwd(), path)
    return path if os.path.isfile(path) else ""


def token_from_file(path):
    """The CONFIG_GADGET_SDK_TOKEN value a fragment/sdkconfig holds, "" if
    absent or empty. Never logs the value."""
    if not path:
        return ""
    for line in Path(path).read_text(errors="replace").splitlines():
        m = TOKEN_LINE.match(line.strip())
        if m:
            value = m.group(1).strip()
            if len(value) >= 2 and value[0] == value[-1] == '"':
                value = value[1:-1]
            return value
    return ""


def check_image(configured, cfg_token, image):
    """Pure verification: (ok, lines). lines carry fingerprints only, never
    token characters. configured = the fragment's token; cfg_token = the
    build sdkconfig's; image = muse-gadget.bin bytes."""
    lines = []
    if cfg_token != configured:
        lines.append(
            "FAIL: the build sdkconfig was configured with a different token "
            f"({fingerprint(cfg_token)}) than the fragment ({fingerprint(configured)}): "
            "stale config, rebuild before flashing")
        return False, lines
    if configured:
        if configured.encode() not in image:
            lines.append(
                "FAIL: the image does not embed the configured token "
                f"({fingerprint(configured)}): a stale or wrong-token build, "
                "rebuild before flashing")
            return False, lines
        lines.append(f"image token matches the configured fragment ({fingerprint(configured)})")
        return True, lines
    found = TOKEN_RE.search(image)
    if found:
        lines.append(
            "FAIL: no token is configured but the image embeds one "
            f"({fingerprint(found.group(0))}): rebuild the token-less image "
            "before flashing")
        return False, lines
    lines.append("token-less image confirmed (no SDK token embedded)")
    return True, lines


def cmd_fingerprint(args):
    path = resolve_token_file(args.token_file)
    token = token_from_file(path)
    src = path if path else "no fragment"
    print(f">> SDK token ({src}): {fingerprint(token)}")
    return 0


def cmd_image(args):
    build = Path(args.build)
    sdkconfig = build / "sdkconfig"
    app = build / "muse-gadget.bin"
    if not sdkconfig.is_file():
        print(f"sdk_token_guard: no build sdkconfig at {sdkconfig} (build first)",
              file=sys.stderr)
        return 2
    if not app.is_file():
        print(f"sdk_token_guard: no app image at {app} (build first)", file=sys.stderr)
        return 2
    path = resolve_token_file(args.token_file)
    configured = token_from_file(path)
    cfg_token = token_from_file(sdkconfig)
    ok, lines = check_image(configured, cfg_token, app.read_bytes())
    for line in lines:
        print(f">> {line}")
    if not ok:
        print("sdk_token_guard: refusing to flash this image (token mismatch). "
              "A token-bearing image is a secret: never share or archive it.",
              file=sys.stderr)
        return 2
    return 0


def self_test():
    tok = "mgst_" + "A1b2C3d4E5f6G7h8I9j0K1l2M3n4O5p6Q7r8S9t0U1v2W3x"
    other = "mgst_" + "Z9y8X7w6V5u4T3s2R1q0P9o8N7m6L5k4J3i2H1g0F9e8D7c"
    cases = [
        # (name, configured, cfg_token, image, expect_ok)
        ("match", tok, tok, b"header" + tok.encode() + b"tail", True),
        ("stale-config", tok, other, b"header" + other.encode(), False),
        ("missing-in-image", tok, tok, b"header no secret here", False),
        ("tokenless-ok", "", "", b"header mgst_... identity strncmp mgst_", True),
        ("unexpected-token", "", "", b"header" + tok.encode(), False),
        ("removed-token-stale-image", "", tok, b"header" + tok.encode(), False),
    ]
    failures = []
    for name, configured, cfg_token, image, expect_ok in cases:
        ok, lines = check_image(configured, cfg_token, image)
        text = "\n".join(lines)
        if ok != expect_ok:
            failures.append(f"{name}: ok={ok}, expected {expect_ok}")
        for secret in (tok, other):
            if secret and secret in text:
                failures.append(f"{name}: output leaked a token")
        if configured and configured in text:
            failures.append(f"{name}: output leaked the configured token")
    # fingerprint shape: length + 8 hex digits, never the secret
    fp = fingerprint(tok)
    if not re.fullmatch(r"\d+ chars, sha256 [0-9a-f]{8}", fp) or tok in fp:
        failures.append(f"fingerprint shape wrong: {fp}")
    if fingerprint("") != "none":
        failures.append("empty fingerprint should be 'none'")
    if failures:
        for f in failures:
            print(f"self-test FAIL: {f}", file=sys.stderr)
        return 1
    print(f"sdk_token_guard self-test: {len(cases)} cases PASS")
    return 0


def main():
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    sub = ap.add_subparsers(dest="cmd", required=True)
    fp = sub.add_parser("fingerprint", help="print the configured token's fingerprint")
    fp.add_argument("--token-file", default=None,
                    help="fragment path (empty = none); default: MUSE_SDK_TOKEN_FRAGMENT "
                         "or ~/.config/muse-gadgets/sdkconfig.sdk_token")
    fp.set_defaults(func=cmd_fingerprint)
    img = sub.add_parser("image", help="verify a built image's token before flashing")
    img.add_argument("build", help="build directory with muse-gadget.bin and sdkconfig")
    img.add_argument("--token-file", default=None)
    img.set_defaults(func=cmd_image)
    st = sub.add_parser("self-test", help="synthetic verification cases, no files")
    st.set_defaults(func=lambda args: self_test())
    args = ap.parse_args()
    return args.func(args)


if __name__ == "__main__":
    sys.exit(main())