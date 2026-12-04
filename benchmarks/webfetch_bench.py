# SPDX-FileCopyrightText: 2026 Paolo Anzani
# SPDX-License-Identifier: Apache-2.0
"""Direct web-fetch extraction benchmark using BrowseComp Long Context.

The benchmark isolates extraction quality: every backend receives the same question
and the same dataset-provided URLs, produces page Markdown/text under the same
per-page budget, and the fixed model answers from that context. A fixed judge model
grades against the reference answer.
"""

from __future__ import annotations

import argparse
import asyncio
import base64
import hashlib
import json
import os
import random
import unicodedata
import re
import subprocess
import sys
import time
import urllib.request
from pathlib import Path
from typing import Any

import httpx
import trafilatura
from stirrup.core.models import SystemMessage, UserMessage, final_text

from codex_subscription_client import CodexSubscriptionClient

DATASET_URL = "https://huggingface.co/datasets/openai/BrowseCompLongContext/resolve/main/browsecomp_longcontext.jsonl"
DEFAULT_CLI = Path(__file__).resolve().parents[1] / "build" / ("webfetch-cli.exe" if os.name == "nt" else "webfetch-cli")
FETCH_HEADERS = {
    "User-Agent": (
        "Mozilla/5.0 (Windows NT 10.0; Win64; x64) AppleWebKit/537.36 "
        "(KHTML, like Gecko) Chrome/124.0.0.0 Safari/537.36"
    ),
    "Accept": "text/html,application/xhtml+xml,application/xml;q=0.9,*/*;q=0.8",
    "Accept-Language": "en-US,en;q=0.9",
}


def derive_key(password: str, length: int) -> bytes:
    key = hashlib.sha256(password.encode()).digest()
    return key * (length // len(key)) + key[: length % len(key)]


def decrypt(ciphertext_b64: str, password: str) -> str:
    encrypted = base64.b64decode(ciphertext_b64)
    key = derive_key(password, len(encrypted))
    return bytes(a ^ b for a, b in zip(encrypted, key)).decode("utf-8", "replace")


def load_browsecomp_longcontext(limit: int, seed: int) -> list[dict[str, Any]]:
    with urllib.request.urlopen(DATASET_URL, timeout=60) as response:
        rows = [json.loads(line) for line in response.read().decode("utf-8").splitlines() if line.strip()]
    data = []
    for index, row in enumerate(rows):
        data.append(
            {
                "id": f"bclc-{index}",
                "problem": decrypt(row["problem"], row["canary"]),
                "answer": decrypt(row["answer"], row["canary"]),
                "urls": json.loads(decrypt(row["urls"], row["canary"])),
            }
        )
    random.Random(seed).shuffle(data)
    return data[:limit]


def cache_path(cache_dir: Path, backend: str, url: str, query: str = "") -> Path:
    digest = hashlib.sha256((url + "\0" + query).encode()).hexdigest()
    return cache_dir / backend / f"{digest}.json"


async def fetch_microcodex(url: str, cli_path: Path, timeout: float, query: str = "") -> dict[str, Any]:
    started = time.perf_counter()
    env = os.environ.copy()
    if os.name == "nt":
        env["PATH"] = r"C:\tools\msys64\ucrt64\bin;C:\tools\msys64\usr\bin;" + env.get("PATH", "")
    try:
        process = await asyncio.create_subprocess_exec(
            str(cli_path),
            "--max-chars",
            "20000",
            *(["--query", query] if query else []),
            url,
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            env=env,
        )
        stdout, stderr = await asyncio.wait_for(process.communicate(), timeout=timeout + 10)
        latency = time.perf_counter() - started
        content = stdout.decode("utf-8", "replace")
        error = stderr.decode("utf-8", "replace").strip()
        return {
            "url": url,
            "ok": process.returncode == 0 and bool(content.strip()),
            "content": content,
            "error": error if process.returncode else "",
            "latency": latency,
            "chars": len(content),
        }
    except Exception as exc:  # subprocess startup and timeout both count as fetch failures
        return {"url": url, "ok": False, "content": "", "error": str(exc), "latency": time.perf_counter() - started, "chars": 0}


async def fetch_trafilatura(url: str, client: httpx.AsyncClient) -> dict[str, Any]:
    started = time.perf_counter()
    try:
        response = await client.get(url)
        response.raise_for_status()
        content = await asyncio.to_thread(trafilatura.extract, response.content, output_format="markdown")
        content = content or ""
        return {
            "url": url,
            "ok": bool(content.strip()),
            "content": content,
            "error": "" if content.strip() else "empty extraction",
            "latency": time.perf_counter() - started,
            "chars": len(content),
        }
    except Exception as exc:
        return {"url": url, "ok": False, "content": "", "error": str(exc), "latency": time.perf_counter() - started, "chars": 0}


async def fetch_one(
    backend: str, url: str, cli_path: Path, http_client: httpx.AsyncClient, timeout: float, query: str = ""
) -> dict[str, Any]:
    if backend == "microcodex":
        return await fetch_microcodex(url, cli_path, timeout, query)
    if backend == "trafilatura":
        return await fetch_trafilatura(url, http_client)
    raise ValueError(f"unknown backend {backend}")


async def fetch_pages(
    backend: str,
    urls: list[list[Any]],
    cli_path: Path,
    cache_dir: Path,
    timeout: float,
    max_urls: int,
    refresh: bool,
    query: str = "",
) -> list[dict[str, Any]]:
    selected = urls[:max_urls]
    cache_dir.joinpath(backend).mkdir(parents=True, exist_ok=True)
    async with httpx.AsyncClient(headers=FETCH_HEADERS, timeout=timeout, follow_redirects=True, max_redirects=5) as http_client:
        async def cached(url: str) -> dict[str, Any]:
            path = cache_path(cache_dir, backend, url, query if backend == "microcodex" else "")
            if not refresh and path.exists():
                return json.loads(path.read_text(encoding="utf-8"))
            result = await fetch_one(backend, url, cli_path, http_client, timeout, query)
            path.write_text(json.dumps(result, ensure_ascii=False), encoding="utf-8")
            return result

        return list(await asyncio.gather(*(cached(str(item[0])) for item in selected)))


def render_context(question: str, pages: list[dict[str, Any]], per_page_chars: int, total_chars: int) -> str:
    parts = []
    used = 0
    for index, page in enumerate(pages, 1):
        body = page["content"] if page["ok"] else f"FETCH ERROR: {page['error']}"
        body = body[:per_page_chars]
        block = f"<document index=\"{index}\" url=\"{page['url']}\">\n{body}\n</document>"
        if used + len(block) > total_chars:
            break
        used += len(block)
        parts.append(block)
    return (
        "Answer the question using only the documents below. Some documents are irrelevant noise. "
        "Reason across the required documents, then finish with one line exactly in the form "
        "`Final Answer: ...`. Keep the final answer concise.\n\n"
        f"Question: {question}\n\n" + "\n\n".join(parts)
    )


def parse_final_answer(text: str) -> str:
    match = re.search(r"final answer\s*:\s*(.+)", text, flags=re.IGNORECASE)
    if match:
        return match.group(1).strip().strip("` ")
    return text.strip().splitlines()[-1].strip() if text.strip() else ""


async def generate_text(client: CodexSubscriptionClient, prompt: str, system: str) -> tuple[str, dict[str, int]]:
    message = await client.generate([SystemMessage(content=system), UserMessage(content=prompt)], {})
    usage = message.token_usage
    return final_text(message.blocks) or "", {"input": usage.input, "answer": usage.answer, "reasoning": usage.reasoning}


def normalized_answer_tokens(text: str) -> set[str]:
    text = unicodedata.normalize("NFKD", text).casefold()
    text = "".join(character for character in text if not unicodedata.combining(character))
    words = re.findall(r"[a-z0-9]+", text)
    ignored = {"the", "a", "an", "of", "in", "on", "for", "and", "dr", "prof", "professor", "mr", "mrs", "ms"}
    return {word for word in words if (len(word) >= 3 or word.isdigit()) and word not in ignored}


async def judge_answer(client: CodexSubscriptionClient, question: str, reference: str, candidate: str) -> tuple[bool, str]:
    reference_tokens = normalized_answer_tokens(reference)
    candidate_tokens = normalized_answer_tokens(candidate)
    if reference_tokens and reference_tokens <= candidate_tokens:
        return True, "candidate contains all substantive reference tokens"
    prompt = (
        "Grade whether the candidate answer is factually correct for the question, using the reference answer. "
        "Accept equivalent names, ordering, formatting, units, and minor phrasing differences. "
        "For multi-part answers, require the substantive parts without important omissions or additions. "
        "Do not accept different spellings or different named entities merely because they are similar. Return only compact JSON: {\"correct\":true,\"why\":\"...\"} or {\"correct\":false,\"why\":\"...\"}.\n\n"
        f"Question: {question}\nReference answer: {reference}\nCandidate answer: {candidate}"
    )
    text, _usage = await generate_text(client, prompt, "You are a strict but fair benchmark judge.")
    match = re.search(r"\{.*\}", text, flags=re.DOTALL)
    try:
        payload = json.loads(match.group(0) if match else text)
        return bool(payload.get("correct")), str(payload.get("why", ""))
    except Exception:
        return False, "judge output was not valid JSON: " + text[:200]


async def run_item(
    item: dict[str, Any],
    backend: str,
    args: argparse.Namespace,
    answer_client: CodexSubscriptionClient,
    judge_client: CodexSubscriptionClient,
) -> dict[str, Any]:
    started = time.perf_counter()
    pages = await fetch_pages(
        backend,
        item["urls"],
        Path(args.cli),
        Path(args.cache_dir),
        args.fetch_timeout,
        args.max_urls,
        args.refresh,
        item["problem"] if args.query_extraction and backend == "microcodex" else "",
    )
    context = render_context(item["problem"], pages, args.per_page_chars, args.total_chars)
    system = "You are a careful research QA system. Use only supplied evidence."
    answer_text, answer_usage = await generate_text(answer_client, context, system)
    candidate = parse_final_answer(answer_text)
    correct, judge_reason = await judge_answer(judge_client, item["problem"], item["answer"], candidate)
    return {
        "id": item["id"],
        "backend": backend,
        "question": item["problem"],
        "reference_answer": item["answer"],
        "candidate_answer": candidate,
        "correct": correct,
        "judge_reason": judge_reason,
        "answer_text": answer_text,
        "usage": answer_usage,
        "latency": time.perf_counter() - started,
        "pages": [
            {"url": page["url"], "ok": page["ok"], "chars": page["chars"], "latency": page["latency"], "error": page["error"]}
            for page in pages
        ],
    }


async def run(args: argparse.Namespace) -> None:
    items = load_browsecomp_longcontext(args.limit, args.seed)
    if args.only_ids:
        wanted = {part.strip() for part in args.only_ids.split(",") if part.strip()}
        items = [item for item in items if item["id"] in wanted]
    backends = args.backends.split(",")
    output_path = Path(args.output)
    output_path.parent.mkdir(parents=True, exist_ok=True)
    answer_client = CodexSubscriptionClient(
        model=args.model,
        context_window_tokens=args.context_window_tokens,
        reasoning_effort=args.effort,
        max_tokens=args.max_tokens,
    )
    judge_client = CodexSubscriptionClient(
        model=args.model,
        context_window_tokens=args.context_window_tokens,
        reasoning_effort=args.effort,
        max_tokens=4096,
    )
    with output_path.open("a", encoding="utf-8", newline="\n") as output:
        for backend in backends:
            for item in items:
                try:
                    result = await run_item(item, backend, args, answer_client, judge_client)
                except Exception as exc:
                    result = {"id": item["id"], "backend": backend, "correct": False, "error": repr(exc)}
                output.write(json.dumps(result, ensure_ascii=False) + "\n")
                output.flush()
                print(
                    f"{backend} {item['id']}: correct={result.get('correct')} "
                    f"candidate={str(result.get('candidate_answer', result.get('error', '')))[:100]}",
                    flush=True,
                )


def main() -> None:
    if hasattr(sys.stdout, "reconfigure"):
        sys.stdout.reconfigure(encoding="utf-8", errors="replace")
    parser = argparse.ArgumentParser()
    parser.add_argument("--limit", type=int, default=5)
    parser.add_argument("--only-ids", default="")
    parser.add_argument("--seed", type=int, default=17)
    parser.add_argument("--backends", default="microcodex,trafilatura")
    parser.add_argument("--output", default="benchmarks/results/browsecomp-longcontext.jsonl")
    parser.add_argument("--cache-dir", default="benchmarks/cache")
    parser.add_argument("--cli", default=str(DEFAULT_CLI))
    parser.add_argument("--model", default="gpt-5.6-luna")
    parser.add_argument("--effort", default="medium")
    parser.add_argument("--context-window-tokens", type=int, default=400_000)
    parser.add_argument("--max-tokens", type=int, default=64_000)
    parser.add_argument("--fetch-timeout", type=float, default=15.0)
    parser.add_argument("--max-urls", type=int, default=12)
    parser.add_argument("--per-page-chars", type=int, default=8000)
    parser.add_argument("--total-chars", type=int, default=100_000)
    parser.add_argument("--refresh", action="store_true")
    parser.add_argument("--query-extraction", action=argparse.BooleanOptionalAction, default=True)
    args = parser.parse_args()
    asyncio.run(run(args))


if __name__ == "__main__":
    main()
