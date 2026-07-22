#!/usr/bin/env python3
"""Guard the request/response cadence required by Volcengine ASR V2."""

from pathlib import Path


ROOT = Path(__file__).resolve().parents[1]
VOLC_ASR = ROOT / "src" / "voice" / "volc_asr.c"


def main() -> int:
    source = VOLC_ASR.read_text(encoding="utf-8")

    required = [
        "static int receive_session_response(",
        "ret = receive_session_response(&ctx, text_out, text_cap);",
        "ret = receive_session_response(&s->tls, s->text, sizeof(s->text));",
        "char text[512];",
        "int final_received;",
        "unsigned char pending[AGENT_ASR_CHUNK_SIZE];",
        "size_t pending_len;",
        "static int stream_flush_audio(",
        "strlcpy(text_out, s->text, text_cap);",
    ]

    forbidden = [
        "send_full_client_request(&ctx, app_id, token, cluster);\n"
        "    if (ret != 0) {\n"
        "        asr_tls_free(&ctx);\n"
        "        return ret;\n"
        "    }\n\n"
        "    ret = receive_session_response",
        "send_full_client_request(&s->tls, s_app_id, s_token,\n"
        "        s_cluster);\n"
        "    if (ret != 0) {\n"
        "        asr_tls_free(&s->tls);\n"
        "        free(s);\n"
        "        return NULL;\n"
        "    }\n\n"
        "    ret = receive_session_response",
    ]

    missing = [token for token in required if token not in source]
    if missing:
        print("volc asr request/response regression: missing " + ", ".join(missing))
        return 1

    present = [token for token in forbidden if token in source]
    if present:
        print("volc asr request/response regression: blocks before first audio")
        return 1

    print("volc asr request/response regression: OK")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
