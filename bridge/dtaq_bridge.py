#!/usr/bin/env python3
"""
dtaq_bridge.py - Off-Box Keyed Data Queue LLM Gateway for BAML on IBM i

Polls keyed Data Queue `<LIB>/BAMLREQ` over SSH (`as400` wrapper or custom CLI),
dispatches each BAML-generated HTTP JSON request to an LLM endpoint (zero
outbound connections from IBM i), and posts the provider JSON response back to
`<LIB>/BAMLRES` under the matching 16-byte correlation key.

Backends:
  --backend anthropic   Calls https://api.anthropic.com/v1/messages ($ANTHROPIC_API_KEY)
  --backend openai      Calls $OPENAI_BASE_URL or request URL ($OPENAI_API_KEY)
  --backend ollama      Calls $OLLAMA_URL or http://localhost:11434/api/generate
  --backend cmd         Pipes prompt on stdin to `--cmd "<command>"` and wraps stdout
"""

from __future__ import annotations

import argparse
import json
import os
import shlex
import subprocess
import sys
import time
import urllib.request
from pathlib import Path
from typing import Optional, Tuple

BAML_ROOT = Path(__file__).resolve().parent.parent
DEFAULT_AS400 = os.environ.get("AS400_BIN") or str(BAML_ROOT.parent / "workbench" / "bin" / "as400")


def sql_quote(s: str) -> str:
    return "'" + s.replace("'", "''") + "'"


def poll_request(as400_bin: str, lib: str, req_q: str, wait_sec: int) -> Optional[Tuple[str, str]]:
    query = (
        "SELECT KEY_DATA, VARCHAR(MESSAGE_DATA_UTF8, 32700) AS MSG "
        f"FROM TABLE(QSYS2.RECEIVE_DATA_QUEUE("
        f"DATA_QUEUE => {sql_quote(req_q)}, "
        f"DATA_QUEUE_LIBRARY => {sql_quote(lib)}, "
        f"REMOVE => 'YES', "
        f"WAIT_TIME => {wait_sec}, "
        f"KEY_DATA => '                ', "
        f"KEY_ORDER => 'GE')) "
        "FETCH FIRST 1 ROW ONLY"
    )
    proc = subprocess.run(
        [as400_bin, "sql", query, "--format", "json"],
        text=True,
        capture_output=True,
    )
    if proc.returncode != 0:
        sys.stderr.write(f"[bridge] poll warning: {proc.stderr.strip()}\n")
        return None
    out = proc.stdout.strip()
    if not out:
        return None
    try:
        rows = json.loads(out)
    except json.JSONDecodeError:
        return None
    if not rows:
        return None
    row = rows[0]
    key = row.get("KEY_DATA") or row.get("key_data") or ""
    msg = row.get("MSG") or row.get("msg") or ""
    if not key or not msg:
        return None
    return key, msg


def send_reply(as400_bin: str, lib: str, res_q: str, corr_key: str, resp_json: str) -> None:
    stmt = (
        "CALL QSYS2.SEND_DATA_QUEUE_UTF8("
        f"MESSAGE_DATA => {sql_quote(resp_json)}, "
        f"DATA_QUEUE => {sql_quote(res_q)}, "
        f"DATA_QUEUE_LIBRARY => {sql_quote(lib)}, "
        f"KEY_DATA => {sql_quote(corr_key)})"
    )
    proc = subprocess.run([as400_bin, "sql", stmt], text=True, capture_output=True)
    if proc.returncode != 0:
        raise RuntimeError(f"Failed to send reply to {lib}/{res_q}: {proc.stderr or proc.stdout}")


def extract_user_prompt(provider: str, req_body_json: str) -> Tuple[str, str]:
    obj = json.loads(req_body_json)
    model = obj.get("model", "")
    if provider == "ollama":
        return model, obj.get("prompt", "")
    msgs = obj.get("messages") or []
    if msgs:
        return model, msgs[-1].get("content", "")
    return model, ""


def wrap_provider_response(provider: str, model: str, text: str) -> str:
    if provider == "anthropic":
        return json.dumps({
            "id": "msg_dtaq_bridge",
            "type": "message",
            "role": "assistant",
            "model": model,
            "stop_reason": "end_turn",
            "content": [{"type": "text", "text": text}],
        }, ensure_ascii=False)
    if provider == "ollama":
        return json.dumps({
            "model": model,
            "done": True,
            "done_reason": "stop",
            "response": text,
        }, ensure_ascii=False)
    return json.dumps({
        "id": "chatcmpl_dtaq_bridge",
        "model": model,
        "choices": [{
            "index": 0,
            "finish_reason": "stop",
            "message": {"role": "assistant", "content": text},
        }],
    }, ensure_ascii=False)


def call_cmd_backend(cmd_str: str, prompt: str) -> str:
    argv = shlex.split(cmd_str)
    proc = subprocess.run(argv, input=prompt, capture_output=True, text=True, timeout=120)
    if proc.returncode != 0:
        raise RuntimeError(f"cmd backend failed: {(proc.stderr or proc.stdout)[-400:]}")
    return proc.stdout


def call_http_backend(backend: str, url: str, req_body_json: str) -> str:
    headers = {"Content-Type": "application/json"}
    if backend == "anthropic":
        headers["x-api-key"] = os.environ["ANTHROPIC_API_KEY"]
        headers["anthropic-version"] = "2023-06-01"
        target_url = url or "https://api.anthropic.com/v1/messages"
    elif backend == "openai":
        headers["Authorization"] = f"Bearer {os.environ['OPENAI_API_KEY']}"
        target_url = os.environ.get("OPENAI_BASE_URL") or url
    else:
        target_url = os.environ.get("OLLAMA_URL") or "http://localhost:11434/api/generate"

    req = urllib.request.Request(
        target_url,
        data=req_body_json.encode("utf-8"),
        headers=headers,
        method="POST",
    )
    with urllib.request.urlopen(req, timeout=60) as resp:
        return resp.read().decode("utf-8")


def main() -> int:
    ap = argparse.ArgumentParser(description="Off-box Keyed Data Queue LLM bridge for IBM i BAML")
    ap.add_argument("--as400", default=DEFAULT_AS400, help="Path to as400 SSH SQL wrapper")
    ap.add_argument("--lib", default=os.environ.get("IBMI_LIB", "APULLIN1"), help="IBM i library holding BAMLREQ/BAMLRES")
    ap.add_argument("--req-q", default="BAMLREQ", help="Request Data Queue name")
    ap.add_argument("--res-q", default="BAMLRES", help="Response Data Queue name")
    ap.add_argument("--backend", default="anthropic",
                    choices=["anthropic", "openai", "ollama", "cmd"])
    ap.add_argument("--cmd", default="", help="Shell command for --backend cmd (reads prompt on stdin)")
    ap.add_argument("--max-requests", type=int, default=0,
                    help="Exit cleanly after serving N requests (0 = run forever)")
    ap.add_argument("--idle-timeout", type=int, default=120,
                    help="Exit if no request arrives within N seconds (0 = forever)")
    args = ap.parse_args()

    if args.backend == "cmd" and not args.cmd:
        ap.error("--cmd is required when --backend=cmd")

    served = 0
    last_activity = time.time()
    print(f"[bridge] listening on {args.lib}/{args.req_q} -> {args.res_q} (backend={args.backend})", flush=True)

    while True:
        item = poll_request(args.as400, args.lib, args.req_q, wait_sec=3)
        if item is None:
            if args.idle_timeout > 0 and (time.time() - last_activity) >= args.idle_timeout:
                print(f"[bridge] idle timeout ({args.idle_timeout}s); exiting after {served} requests", flush=True)
                return 0
            continue

        last_activity = time.time()
        corr_key, payload = item
        parts = payload.split("\n", 2)
        if len(parts) < 3:
            err_json = json.dumps({"type": "error", "error": {"message": "Malformed DTAQ payload"}})
            send_reply(args.as400, args.lib, args.res_q, corr_key, err_json)
            continue

        provider, url, req_body = parts[0].strip(), parts[1].strip(), parts[2]
        t0 = time.time()
        try:
            if args.backend == "cmd":
                req_model, prompt = extract_user_prompt(provider, req_body)
                print(f"[bridge] key={corr_key.strip()} provider={provider} -> cmd ({len(prompt)}B prompt)", flush=True)
                raw_text = call_cmd_backend(args.cmd, prompt)
                resp_json = wrap_provider_response(provider, req_model, raw_text)
            else:
                print(f"[bridge] key={corr_key.strip()} provider={provider} -> {args.backend}", flush=True)
                resp_json = call_http_backend(args.backend, url, req_body)

            send_reply(args.as400, args.lib, args.res_q, corr_key, resp_json)
            dt = time.time() - t0
            print(f"[bridge] key={corr_key.strip()} replied ({len(resp_json)}B) in {dt:.2f}s", flush=True)
        except Exception as exc:
            err_json = json.dumps({"type": "error", "error": {"message": str(exc)[:200]}})
            send_reply(args.as400, args.lib, args.res_q, corr_key, err_json)
            print(f"[bridge] key={corr_key.strip()} ERROR: {exc}", file=sys.stderr, flush=True)

        served += 1
        if args.max_requests > 0 and served >= args.max_requests:
            print(f"[bridge] served {served} request(s); exiting cleanly", flush=True)
            return 0


if __name__ == "__main__":
    raise SystemExit(main())
