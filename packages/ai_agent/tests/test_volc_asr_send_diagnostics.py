#!/usr/bin/env python3
"""Regression guard for board-visible Volcengine ASR send diagnostics."""

from pathlib import Path


ROOT = Path(__file__).resolve().parents[1]
VOLC_ASR = ROOT / "src" / "voice" / "volc_asr.c"


def main() -> int:
    source = VOLC_ASR.read_text(encoding="utf-8")

    required = [
        "tls_write_all(asr_tls_ctx_t* ctx,",
        "const char* stage",
        "saved_errno = errno",
        '"[%s] ssl_write stage=%s offset=%zu/%zu "',
        '"ret=-0x%04x errno=%d\\n"',
        'tls_write_all(ctx, hdr, hdr_len, "ws_header")',
        'tls_write_all(ctx, chunk, clen, "ws_payload")',
    ]

    missing = [token for token in required if token not in source]
    if missing:
        print("volc asr send diagnostics regression: missing " + ", ".join(missing))
        return 1

    print("volc asr send diagnostics regression: OK")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
