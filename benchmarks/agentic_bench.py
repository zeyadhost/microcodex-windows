# SPDX-FileCopyrightText: 2026 Paolo Anzani
# SPDX-License-Identifier: Apache-2.0
"""AA-style agentic search/fetch benchmark harness.

Search is intentionally fixed across backends so only the web_fetch implementation
changes. DeepSearchQA is public; AA-Omniscience is private, so results are AA-style
rather than official Artificial Analysis Search Index scores.
"""

from __future__ import annotations

import argparse
import asyncio
import base64
import csv
import json
import os
import re
import subprocess
import sys
import time
import urllib.parse
import urllib.request
from pathlib import Path
from typing import Annotated, Any

import httpx
import trafilatura
from bs4 import BeautifulSoup
from pydantic import BaseModel, Field
from stirrup import Agent, Tool, ToolResult, ToolUseCountMetadata
from stirrup.core.models import SystemMessage, UserMessage, final_text

from codex_subscription_client import CodexSubscriptionClient
from webfetch_bench import FETCH_HEADERS, generate_text, judge_answer, parse_final_answer

DEEPSEARCHQA_URL = "https://huggingface.co/datasets/google/deepsearchqa/resolve/main/DSQA-full.csv"
DEFAULT_CLI = Path(__file__).resolve().parents[1] / "build" / ("webfetch-cli.exe" if os.name == "nt" else "webfetch-cli")
MAX_FETCH_OUTPUT_CHARS = 40_000


class WebSearchParams(BaseModel):
    query: Annotated[str, Field(description="Web search query")]


class WebFetchParams(BaseModel):
    url: Annotated[str, Field(description="Public HTTP or HTTPS URL to fetch")]


class ResearchFinishParams(BaseModel):
    answer: Annotated[str, Field(description="Concise final benchmark answer only; no explanation or citations")]


async def research_finish_executor(params: ResearchFinishParams) -> ToolResult[ToolUseCountMetadata]:
    return ToolResult(content=params.answer, metadata=ToolUseCountMetadata(), success=True)


RESEARCH_FINISH_TOOL = Tool[ResearchFinishParams, ToolUseCountMetadata](
    name="finish_answer",
    description="Finish the research task. The answer field must contain only the concise final answer.",
    parameters=ResearchFinishParams,
    executor=research_finish_executor,
)


def decode_bing_url(url: str) -> str:
    try:
        parsed = urllib.parse.urlparse(url)
        if "bing.com" not in parsed.netloc:
            return url
        encoded = urllib.parse.parse_qs(parsed.query).get("u", [""])[0]
        if not encoded.startswith("a1"):
            return url
        payload = encoded[2:]
        payload += "=" * (-len(payload) % 4)
        return base64.urlsafe_b64decode(payload.encode()).decode("utf-8", "replace")
    except Exception:
        return url


async def bing_search(query: str, count: int = 10) -> list[dict[str, str]]:
    url = "https://www.bing.com/search?" + urllib.parse.urlencode({"q": query, "count": count})
    async with httpx.AsyncClient(headers=FETCH_HEADERS, timeout=15, follow_redirects=True) as client:
        response = await client.get(url)
        response.raise_for_status()
    soup = BeautifulSoup(response.content, "html.parser")
    results = []
    for item in soup.select("li.b_algo"):
        anchor = item.select_one("h2 a")
        if anchor is None:
            continue
        snippet = item.select_one(".b_caption p")
        results.append(
            {
                "title": anchor.get_text(" ", strip=True),
                "url": decode_bing_url(str(anchor.get("href", ""))),
                "description": snippet.get_text(" ", strip=True) if snippet else "",
            }
        )
        if len(results) >= count:
            break
    return results


def make_search_tool() -> Tool[WebSearchParams, ToolUseCountMetadata]:
    async def executor(params: WebSearchParams) -> ToolResult[ToolUseCountMetadata]:
        try:
            results = await bing_search(params.query)
            body = "\n".join(
                f"<result><title>{r['title']}</title><url>{r['url']}</url><description>{r['description']}</description></result>"
                for r in results
            )
            return ToolResult(content=f"<results>{body}</results>", metadata=ToolUseCountMetadata())
        except Exception as exc:
            return ToolResult(content=f"<error>{exc}</error>", success=False, metadata=ToolUseCountMetadata())

    return Tool[WebSearchParams, ToolUseCountMetadata](
        name="web_search",
        description="Search the public web. Returns up to 10 results with title, URL, and description.",
        parameters=WebSearchParams,
        executor=executor,
    )


async def microcodex_fetch(url: str, cli_path: Path, timeout: float) -> str:
    env = os.environ.copy()
    if os.name == "nt":
        env["PATH"] = r"C:\tools\msys64\ucrt64\bin;C:\tools\msys64\usr\bin;" + env.get("PATH", "")
    process = await asyncio.create_subprocess_exec(
        str(cli_path), "--max-chars", str(MAX_FETCH_OUTPUT_CHARS), url,
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        env=env,
    )
    stdout, stderr = await asyncio.wait_for(process.communicate(), timeout=timeout + 10)
    if process.returncode != 0:
        raise RuntimeError(stderr.decode("utf-8", "replace").strip() or f"webfetch exited {process.returncode}")
    return stdout.decode("utf-8", "replace")


async def trafilatura_fetch(url: str, timeout: float) -> str:
    async with httpx.AsyncClient(headers=FETCH_HEADERS, timeout=timeout, follow_redirects=True, max_redirects=5) as client:
        response = await client.get(url)
        response.raise_for_status()
    content = await asyncio.to_thread(trafilatura.extract, response.content, output_format="markdown")
    if not content:
        raise RuntimeError("empty extraction")
    return content[:MAX_FETCH_OUTPUT_CHARS]


def make_fetch_tool(backend: str, cli_path: Path, timeout: float) -> Tool[WebFetchParams, ToolUseCountMetadata]:
    async def executor(params: WebFetchParams) -> ToolResult[ToolUseCountMetadata]:
        try:
            if backend == "microcodex":
                content = await microcodex_fetch(params.url, cli_path, timeout)
            elif backend == "trafilatura":
                content = await trafilatura_fetch(params.url, timeout)
            else:
                raise ValueError(f"unknown backend {backend}")
            return ToolResult(
                content=f"<web_fetch><url>{params.url}</url><body>{content[:MAX_FETCH_OUTPUT_CHARS]}</body></web_fetch>",
                metadata=ToolUseCountMetadata(),
            )
        except Exception as exc:
            return ToolResult(
                content=f"<web_fetch><url>{params.url}</url><error>{exc}</error></web_fetch>",
                success=False,
                metadata=ToolUseCountMetadata(),
            )

    return Tool[WebFetchParams, ToolUseCountMetadata](
        name="web_fetch",
        description="Fetch a public web page and return extracted main content as Markdown.",
        parameters=WebFetchParams,
        executor=executor,
    )


def load_deepsearchqa(limit: int, seed: int) -> list[dict[str, Any]]:
    with urllib.request.urlopen(DEEPSEARCHQA_URL, timeout=60) as response:
        text = response.read().decode("utf-8-sig")
    rows = list(csv.DictReader(text.splitlines()))
    import random

    random.Random(seed).shuffle(rows)
    return [
        {"id": f"dsqa-{index}", "problem": row["problem"], "answer": row["answer"], "category": row.get("problem_category", "")}
        for index, row in enumerate(rows[:limit])
    ]


async def run_question(
    item: dict[str, Any],
    backend: str,
    args: argparse.Namespace,
    judge_client: CodexSubscriptionClient,
) -> dict[str, Any]:
    started = time.perf_counter()
    client = CodexSubscriptionClient(
        model=args.model,
        context_window_tokens=args.context_window_tokens,
        reasoning_effort=args.effort,
        max_tokens=args.max_tokens,
    )
    tools = [make_search_tool(), make_fetch_tool(backend, Path(args.cli), args.fetch_timeout)]
    agent = Agent(
        client=client,
        name=f"bench-{backend}",
        max_turns=args.max_turns,
        tools=tools,
        finish_tool=RESEARCH_FINISH_TOOL,
        system_prompt=(
            "You are solving a difficult fact-finding benchmark. Use web_search and web_fetch strategically. "
            "Search, open promising sources, cross-check important facts, and avoid giving up early. "
            "When confident, call finish_answer. The answer field must contain only the concise final answer, "
            "with no explanation, citations, uncertainty language, or extra text."
        ),
    )
    try:
        finish, history, metadata = await agent.run(item["problem"])
        candidate = finish.answer.strip() if finish is not None else ""
        if not candidate:
            final_message = next((m for m in reversed(history[-1]) if getattr(m, "role", "") == "assistant"), None)
            candidate = parse_final_answer(final_text(final_message.blocks) or "") if final_message else ""
        correct, judge_reason = await judge_answer(judge_client, item["problem"], item["answer"], candidate)
        tool_uses = {name: sum(getattr(entry, "num_uses", 1) for entry in entries) for name, entries in metadata.items()}
        return {
            "id": item["id"],
            "backend": backend,
            "question": item["problem"],
            "reference_answer": item["answer"],
            "candidate_answer": candidate,
            "correct": correct,
            "judge_reason": judge_reason,
            "turns": len(history),
            "tool_uses": tool_uses,
            "latency": time.perf_counter() - started,
        }
    except Exception as exc:
        return {
            "id": item["id"],
            "backend": backend,
            "question": item["problem"],
            "reference_answer": item["answer"],
            "candidate_answer": "",
            "correct": False,
            "error": repr(exc),
            "latency": time.perf_counter() - started,
        }


async def run(args: argparse.Namespace) -> None:
    items = load_deepsearchqa(args.limit, args.seed)
    judge_client = CodexSubscriptionClient(
        model=args.model,
        context_window_tokens=args.context_window_tokens,
        reasoning_effort=args.effort,
        max_tokens=4096,
    )
    output_path = Path(args.output)
    output_path.parent.mkdir(parents=True, exist_ok=True)
    with output_path.open("a", encoding="utf-8", newline="\n") as output:
        for backend in args.backends.split(","):
            for item in items:
                result = await run_question(item, backend, args, judge_client)
                output.write(json.dumps(result, ensure_ascii=False) + "\n")
                output.flush()
                print(
                    f"{backend} {item['id']}: correct={result.get('correct')} "
                    f"candidate={str(result.get('candidate_answer', result.get('error', '')))[:100]}",
                    flush=True,
                )


def main() -> None:
    parser = argparse.ArgumentParser()
    parser.add_argument("--limit", type=int, default=3)
    parser.add_argument("--seed", type=int, default=17)
    parser.add_argument("--backends", default="microcodex,trafilatura")
    parser.add_argument("--output", default="benchmarks/results/deepsearchqa-agentic.jsonl")
    parser.add_argument("--cli", default=str(DEFAULT_CLI))
    parser.add_argument("--model", default="gpt-5.6-luna")
    parser.add_argument("--effort", default="medium")
    parser.add_argument("--context-window-tokens", type=int, default=400_000)
    parser.add_argument("--max-tokens", type=int, default=64_000)
    parser.add_argument("--max-turns", type=int, default=25)
    parser.add_argument("--fetch-timeout", type=float, default=15.0)
    args = parser.parse_args()
    asyncio.run(run(args))


if __name__ == "__main__":
    main()
