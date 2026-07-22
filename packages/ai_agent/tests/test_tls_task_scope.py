#!/usr/bin/env python3
"""Regression guard for task-scoped, origin-bound TLS sessions."""

from pathlib import Path


ROOT = Path(__file__).resolve().parents[1]
TLS_H = ROOT / "src" / "infra" / "vela_tls.h"
TLS_C = ROOT / "src" / "infra" / "vela_tls.c"
LLM = ROOT / "src" / "llm" / "llm_proxy.c"
NSH = ROOT / "src" / "channels" / "nsh_commands.c"


def _function(source: str, signature: str) -> str:
    start = source.index(signature)
    brace = source.index("{", start)
    depth = 0
    for pos in range(brace, len(source)):
        if source[pos] == "{":
            depth += 1
        elif source[pos] == "}":
            depth -= 1
            if depth == 0:
                return source[start : pos + 1]
    raise AssertionError("unterminated function: " + signature)


def _check(condition: bool, message: str, failures: list[str]) -> None:
    if not condition:
        failures.append(message)


def main() -> int:
    header = TLS_H.read_text(encoding="utf-8")
    source = TLS_C.read_text(encoding="utf-8")
    llm = LLM.read_text(encoding="utf-8")
    nsh = NSH.read_text(encoding="utf-8")
    failures: list[str] = []

    for stale in (
        "static conn_slot_t s_pool",
        "pool_acquire(",
        "pool_release(",
        "Reusing pooled connection",
    ):
        _check(stale not in source,
               "cross-task TLS pool remains: " + stale, failures)

    for api in (
        "typedef struct vela_tls_session_s",
        "vela_tls_session_init(",
        "vela_https_request_session(",
        "vela_tls_session_close(",
    ):
        _check(api in header, "missing public session API: " + api, failures)

    if "vela_https_request_session(" in source:
        request = _function(source, "int vela_https_request_session(")
        request_head = request[: request.index("{")]
        _check("const char* host" not in request_head
               and "const char *host" not in request_head
               and "const char* port" not in request_head
               and "const char *port" not in request_head,
               "session request can be rebound to another origin", failures)
        _check("vela_tls_session_validate_owner(session)" in request,
               "session request does not validate getpid owner", failures)
        if ("vela_tls_session_validate_owner(session)" in request
                and "session->impl" in request):
            _check(request.index("vela_tls_session_validate_owner(session)")
                   < request.index("session->impl"),
                   "session request touches impl before owner validation", failures)
        _check("application_bytes_written == 0"
               "\n                    || tls_method_retry_safe(method)" in request,
               "write failure can replay a partially-written POST", failures)
        _check("attempt == 0 && tls_method_retry_safe(method)" in request,
               "read failure can replay a completed POST", failures)

    if "vela_tls_session_close(" in source:
        close = _function(source, "int vela_tls_session_close(")
        _check("vela_tls_session_validate_owner(session)" in close,
               "session close does not validate getpid owner", failures)
        if ("vela_tls_session_validate_owner(session)" in close
                and "session->impl" in close):
            _check(close.index("vela_tls_session_validate_owner(session)")
                   < close.index("session->impl"),
                   "session close touches impl before owner validation", failures)

    for token in (
        "owner_pid = getpid()",
        "CLOCK_MONOTONIC",
        "VELA_TLS_CONNECT_TIMEOUT_MS",
        "VELA_TLS_WRITE_TIMEOUT_MS",
        "VELA_TLS_READ_IDLE_TIMEOUT_MS",
        "VELA_TLS_REQUEST_TIMEOUT_MS",
        "application_bytes_written",
        "stage=init",
        "stage=dns",
        "stage=connect",
        "stage=handshake",
        "stage=write",
        "stage=first_byte",
        "stage=read",
        "stage=done",
    ):
        _check(token in source, "missing TLS invariant/log token: " + token,
               failures)

    if "int vela_https_request(" in source:
        wrapper = _function(source, "int vela_https_request(")
        for token in (
            "vela_tls_session_init(",
            "vela_https_request_session(",
            "vela_tls_session_close(",
        ):
            _check(token in wrapper,
                   "legacy HTTPS wrapper is not single-session: " + token,
                   failures)

    for stale in ("llm_http_via_proxy(", "network_get_retry_max("):
        _check(stale not in llm,
               "LLM bypasses session retry policy: " + stale, failures)
    for token in ("vela_tls_session_init(",
                  "vela_https_post_json_session(",
                  "vela_tls_session_close("):
        _check(token in llm,
               "LLM direct request misses explicit session API: " + token,
               failures)

    if "static void cmd_llm_test(" in nsh:
        llm_test = _function(nsh, "static void cmd_llm_test(")
        _check("fflush(stdout);" in llm_test,
               "llm_test does not flush output before the network call",
               failures)
        if "fflush(stdout);" in llm_test and "ret = llm_chat(" in llm_test:
            _check(llm_test.index("fflush(stdout);")
                   < llm_test.index("ret = llm_chat("),
                   "llm_test flush occurs after the network call", failures)

    if failures:
        print("TLS task-scope regression: FAIL")
        for failure in failures:
            print(" - " + failure)
        return 1

    print("TLS task-scope regression: OK")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
