# SPDX-FileCopyrightText: 2026 Paolo Anzani
# SPDX-License-Identifier: Apache-2.0
"""AA-style end-to-end agentic search/fetch benchmark.

This harness follows the Artificial Analysis Search API shape: a fixed Stirrup
candidate harness and judge model, up to 25 turns, up to 10 search results, a
15-second fetch timeout, DeepSearchQA, BrowseComp, and AA-Omniscience. It is a
close reproduction rather than an official score because AA's exact hard
BrowseComp subset and private Omniscience slice are not public.

Search discovery is fixed across fetch backends. The default search backend uses
the Codex subscription account's server-side web_search tool as a search oracle,
then returns URLs independently of the answer model. Only web_fetch changes.
"""

from __future__ import annotations

import argparse
import asyncio
import base64
import csv
import hashlib
import json
import os
import random
import re
import subprocess
import sys
import time
import unicodedata
import urllib.parse
import uuid
from pathlib import Path
from typing import Annotated, Any

import httpx
import trafilatura
from pydantic import BaseModel, Field
from stirrup import Agent, Tool, ToolResult, ToolUseCountMetadata
from stirrup.core.models import final_text

from codex_subscription_client import CodexSubscriptionClient
from fusion_search import fusion_search

DEEPSEARCHQA_URL = "https://huggingface.co/datasets/google/deepsearchqa/resolve/main/DSQA-full.csv"
OMNISCIENCE_URL = "https://huggingface.co/datasets/ArtificialAnalysis/AA-Omniscience-Public/resolve/main/AA-Omniscience_dataset_public.csv"
BROWSECOMP_URL = "https://openaipublic.blob.core.windows.net/simple-evals/browse_comp_test_set.csv"
DEFAULT_CLI = Path(__file__).resolve().parents[1] / "build" / ("webfetch-cli.exe" if os.name == "nt" else "webfetch-cli")
MAX_FETCH_OUTPUT_CHARS = 40_000
MAX_SEARCH_RESULTS = 10

FETCH_HEADERS = {
    "User-Agent": (
        "Mozilla/5.0 (Windows NT 10.0; Win64; x64) AppleWebKit/537.36 "
        "(KHTML, like Gecko) Chrome/124.0.0.0 Safari/537.36"
    ),
    "Accept": "text/html,application/xhtml+xml,application/xml;q=0.9,*/*;q=0.8",
    "Accept-Language": "en-US,en;q=0.9",
}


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


def derive_key(password: str, length: int) -> bytes:
    key = hashlib.sha256(password.encode()).digest()
    return key * (length // len(key)) + key[: length % len(key)]


def decrypt(ciphertext_b64: str, password: str) -> str:
    encrypted = base64.b64decode(ciphertext_b64)
    key = derive_key(password, len(encrypted))
    return bytes(a ^ b for a, b in zip(encrypted, key)).decode("utf-8", "replace")


async def download_text(url: str, cache_dir: Path) -> str:
    cache_dir.mkdir(parents=True, exist_ok=True)
    path = cache_dir / (hashlib.sha256(url.encode()).hexdigest() + ".txt")
    if path.exists():
        return path.read_text(encoding="utf-8-sig")
    async with httpx.AsyncClient(timeout=60, follow_redirects=True) as client:
        response = await client.get(url)
        response.raise_for_status()
    text = response.content.decode("utf-8-sig", "replace")
    path.write_text(text, encoding="utf-8")
    return text


def sample_rows(rows: list[dict[str, Any]], limit: int, seed: int) -> list[dict[str, Any]]:
    rows = list(rows)
    random.Random(seed).shuffle(rows)
    return rows[:limit]


async def load_dataset(name: str, limit: int, seed: int, cache_dir: Path) -> list[dict[str, Any]]:
    if name == "deepsearchqa":
        text = await download_text(DEEPSEARCHQA_URL, cache_dir)
        rows = list(csv.DictReader(text.splitlines()))
        return [
            {
                "id": f"dsqa-{row_index}",
                "dataset": name,
                "problem": row["problem"],
                "answer": row["answer"],
                "answer_type": row.get("answer_type", "Single Answer"),
            }
            for row_index, row in enumerate(sample_rows(rows, limit, seed))
        ]
    if name == "omniscience":
        text = await download_text(OMNISCIENCE_URL, cache_dir)
        rows = list(csv.DictReader(text.splitlines()))
        return [
            {
                "id": f"omni-{row['question_id']}",
                "dataset": name,
                "problem": row["question"],
                "answer": row["answer"],
                "domain": row.get("domain", ""),
            }
            for row in sample_rows(rows, limit, seed)
        ]
    if name == "browsecomp":
        text = await download_text(BROWSECOMP_URL, cache_dir)
        rows = list(csv.DictReader(text.splitlines()))
        return [
            {
                "id": f"bc-{row_index}",
                "dataset": name,
                "problem": decrypt(row["problem"], row["canary"]),
                "answer": decrypt(row["answer"], row["canary"]),
                "topic": row.get("problem_topic", ""),
            }
            for row_index, row in enumerate(sample_rows(rows, limit, seed))
        ]
    raise ValueError(f"unknown dataset {name}")


def stable_json_path(cache_dir: Path, namespace: str, key: str) -> Path:
    return cache_dir / namespace / (hashlib.sha256(key.encode()).hexdigest() + ".json")


def valid_result_url(url: str) -> bool:
    try:
        parsed = urllib.parse.urlparse(url)
        return parsed.scheme in {"http", "https"} and bool(parsed.netloc)
    except Exception:
        return False


def parse_search_json(text: str) -> list[dict[str, str]]:
    candidates = [text.strip()]
    start = text.find("[")
    end = text.rfind("]")
    if start >= 0 and end > start:
        candidates.insert(0, text[start : end + 1])
    for candidate in candidates:
        try:
            decoded = json.loads(candidate)
        except json.JSONDecodeError:
            continue
        if not isinstance(decoded, list):
            continue
        results = []
        for item in decoded:
            if not isinstance(item, dict):
                continue
            url = str(item.get("url", "")).strip()
            if not valid_result_url(url):
                continue
            results.append(
                {
                    "title": str(item.get("title", "")).strip(),
                    "url": url,
                    "description": str(item.get("description", "")).strip(),
                }
            )
            if len(results) >= MAX_SEARCH_RESULTS:
                break
        if results:
            return results
    return []


async def native_codex_web_search(query: str, client: CodexSubscriptionClient) -> tuple[list[dict[str, str]], list[list[str]]]:
    prompt = (
        "Use web search for this exact query: "
        + query
        + "\nReturn ONLY a JSON array of up to 10 useful source objects with keys title,url,description. "
        "Do not answer the query. Do not use Markdown, citations, comments, or trailing text."
    )
    payload = {
        "model": client.model_slug,
        "input": [{"role": "user", "content": [{"type": "input_text", "text": prompt}]}],
        "max_output_tokens": 4000,
        "tools": [{"type": "web_search"}],
        "tool_choice": "required",
        "reasoning": {"effort": "low"},
        "store": False,
        "stream": True,
        "include": ["reasoning.encrypted_content"],
    }
    timeout = httpx.Timeout(120.0, connect=30.0)

    async with httpx.AsyncClient(timeout=timeout) as http_client:
        access_token, account_id = await client._refresh_credentials(http_client)
        headers = {
            "Authorization": "Bearer " + access_token,
            "Content-Type": "application/json",
            "Accept": "text/event-stream",
            "originator": "codex_cli_rs",
            "session-id": client._session_id,
            "thread-id": client._session_id,
            "x-client-request-id": str(uuid.uuid4()),
        }
        if account_id:
            headers["ChatGPT-Account-ID"] = account_id
        text = ""
        deltas: list[str] = []
        queries: list[list[str]] = []
        async with http_client.stream("POST", client._endpoint, json=payload, headers=headers) as response:
            if response.status_code < 200 or response.status_code >= 300:
                body = (await response.aread())[:1000].decode("utf-8", "replace")
                raise RuntimeError(f"Codex native web search returned HTTP {response.status_code}: {body}")
            async for item in client._sse_data_items(response):
                item_type = item.get("type")
                if item_type == "response.output_text.done":
                    text = item.get("text", "") or text
                elif item_type == "response.output_text.delta":
                    deltas.append(item.get("delta", ""))
                elif item_type == "response.output_item.done":
                    output_item = item.get("item")
                    if isinstance(output_item, dict) and output_item.get("type") == "web_search_call":
                        action = output_item.get("action")
                        if isinstance(action, dict) and isinstance(action.get("queries"), list):
                            queries.append([str(q) for q in action["queries"]])
    if not text:
        text = "".join(deltas)
    results = parse_search_json(text)
    if not results:
        raise RuntimeError("native web search returned no parseable result URLs")
    return results, queries


class SearchBackend:
    def __init__(self, client: CodexSubscriptionClient, cache_dir: Path, refresh: bool, concurrency: int = 2,
                 mode: str = "oracle") -> None:
        self.client = client
        self.cache_dir = cache_dir
        self.refresh = refresh
        self.lock = asyncio.Semaphore(concurrency)
        self.mode = mode

    async def search(self, query: str) -> tuple[list[dict[str, str]], list[list[str]], bool]:
        path = stable_json_path(self.cache_dir, "search" if self.mode == "oracle" else "search-fusion", query)
        if not self.refresh and path.exists():
            cached = json.loads(path.read_text(encoding="utf-8"))
            return cached["results"], cached.get("queries", []), True
        async with self.lock:
            if not self.refresh and path.exists():
                cached = json.loads(path.read_text(encoding="utf-8"))
                return cached["results"], cached.get("queries", []), True
            last_error: Exception | None = None
            for attempt in range(2):
                try:
                    if self.mode == "fusion":
                        results, sub_queries = await fusion_search(query, self.client, native_codex_web_search)
                        queries = [[q] for q in sub_queries]
                    else:
                        results, queries = await native_codex_web_search(query, self.client)
                    break
                except Exception as exc:
                    last_error = exc
                    if attempt == 0:
                        await asyncio.sleep(1.0)
            else:
                raise RuntimeError(f"native web search failed twice: {last_error}")
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_text(json.dumps({"query": query, "results": results, "queries": queries}, ensure_ascii=False), encoding="utf-8")
            return results, queries, False


def make_search_tool(search_backend: SearchBackend) -> Tool[WebSearchParams, ToolUseCountMetadata]:
    async def executor(params: WebSearchParams) -> ToolResult[ToolUseCountMetadata]:
        try:
            results, queries, cached = await search_backend.search(params.query)
            body = "\n".join(
                f"<result><title>{r['title']}</title><url>{r['url']}</url><description>{r['description']}</description></result>"
                for r in results[:MAX_SEARCH_RESULTS]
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
    stdout, stderr = await asyncio.wait_for(process.communicate(), timeout=timeout)
    if process.returncode != 0:
        raise RuntimeError(stderr.decode("utf-8", "replace").strip() or f"webfetch exited {process.returncode}")
    content = stdout.decode("utf-8", "replace")
    if not content.strip():
        raise RuntimeError("empty extraction")
    return content


async def trafilatura_fetch(url: str, timeout: float) -> str:
    async with httpx.AsyncClient(headers=FETCH_HEADERS, timeout=timeout, follow_redirects=True, max_redirects=5) as client:
        response = await client.get(url)
        response.raise_for_status()
    content = await asyncio.to_thread(trafilatura.extract, response.content, output_format="markdown")
    if not content:
        raise RuntimeError("empty extraction")
    return content[:MAX_FETCH_OUTPUT_CHARS]


class FetchBackend:
    def __init__(self, backend: str, cli_path: Path, cache_dir: Path, timeout: float, refresh: bool) -> None:
        self.backend = backend
        self.cli_path = cli_path
        self.cache_dir = cache_dir
        self.timeout = timeout
        self.refresh = refresh

    async def fetch(self, url: str) -> str:
        path = stable_json_path(self.cache_dir, "fetch-" + self.backend, url)
        if not self.refresh and path.exists():
            cached = json.loads(path.read_text(encoding="utf-8"))
            if cached.get("ok"):
                return cached["content"]
            raise RuntimeError(cached.get("error", "cached fetch failure"))
        try:
            if self.backend == "microcodex":
                content = await microcodex_fetch(url, self.cli_path, self.timeout)
            elif self.backend == "trafilatura":
                content = await trafilatura_fetch(url, self.timeout)
            else:
                raise ValueError(f"unknown backend {self.backend}")
            record = {"url": url, "ok": True, "content": content[:MAX_FETCH_OUTPUT_CHARS], "error": ""}
        except Exception as exc:
            record = {"url": url, "ok": False, "content": "", "error": str(exc)}
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_text(json.dumps(record, ensure_ascii=False), encoding="utf-8")
        if not record["ok"]:
            raise RuntimeError(record["error"])
        return record["content"]


def make_fetch_tool(fetch_backend: FetchBackend) -> Tool[WebFetchParams, ToolUseCountMetadata]:
    async def executor(params: WebFetchParams) -> ToolResult[ToolUseCountMetadata]:
        try:
            content = await fetch_backend.fetch(params.url)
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


EXACT_JUDGE_TEMPLATE = """
Judge whether the following [response] to [question] is correct or not based on the precise and unambiguous [correct_answer] below.

[question]: {question}

[response]: {response}

Your judgement must be in the format and criteria specified below:

extracted_final_answer: The final exact answer extracted from the [response]. Put the extracted answer as 'None' if there is no exact, final answer to extract from the response.

[correct_answer]: {correct_answer}

reasoning: Explain why the extracted_final_answer is correct or incorrect based on [correct_answer], focusing only on if there are meaningful differences between [correct_answer] and the extracted_final_answer. Do not comment on any background to the problem, do not attempt to solve the problem, do not argue for any answer different than [correct_answer], focus only on whether the answers match.

correct: Answer 'yes' if extracted_final_answer matches the [correct_answer] given above, or is within a small margin of error for numerical problems. Answer 'no' otherwise.

confidence: The extracted confidence score between 0% and 100% from [response]. Put 100 if there is no confidence score available.
""".strip()


async def generate_plain_text(client: CodexSubscriptionClient, prompt: str) -> str:
    from stirrup.core.models import UserMessage

    message = await client.generate([UserMessage(content=prompt)], {})
    return final_text(message.blocks) or ""


async def exact_judge(client: CodexSubscriptionClient, question: str, reference: str, candidate: str) -> tuple[bool, str]:
    if not candidate.strip():
        return False, "empty candidate"
    grading = await generate_plain_text(
        client,
        EXACT_JUDGE_TEMPLATE.format(question=question, correct_answer=reference, response=candidate),
    )
    match = re.search(r"correct:\s*(yes|no)", grading, re.IGNORECASE)
    return bool(match and match.group(1).lower() == "yes"), grading[:1000]


def normalize_answer_item(text: str) -> str:
    text = unicodedata.normalize("NFKD", text).casefold()
    text = "".join(character for character in text if not unicodedata.combining(character))
    text = re.sub(r"\([^)]*\)", " ", text)
    text = re.sub(r"[^a-z0-9]+", " ", text)
    return " ".join(text.split())


def split_answer_items(text: str) -> list[str]:
    pieces = re.split(r"\n|;", text)
    if len(pieces) == 1:
        pieces = text.split(",")
    return [piece.strip() for piece in pieces if piece.strip()]


DSQA_MATCH_TEMPLATE = """
You are a strict benchmark answer matcher. Compare the candidate answer set with the reference answer set.

Question:
{question}

Reference answer items (JSON array):
{reference_items}

Candidate answer:
{candidate}

Treat aliases, equivalent spellings, translated names, and unambiguous abbreviations as matches only when they clearly denote the same entity/value. Do not use outside knowledge to add missing answers. Return ONLY JSON with this exact shape:
{{
  "reference_matches": [
    {{"reference_item": "...", "matched_candidate_item": "..." or null, "correct": true or false}}
  ],
  "candidate_judgements": [
    {{"candidate_item": "...", "matches_any_reference_item": true or false}}
  ]
}}
Include every reference item and every independently meaningful candidate item exactly once. Ignore explanations, citations, duplicates, and hedging when identifying candidate items.
""".strip()


def extract_json_object(text: str) -> dict[str, Any] | None:
    start = text.find("{")
    end = text.rfind("}")
    if start < 0 or end <= start:
        return None
    try:
        value = json.loads(text[start : end + 1])
    except json.JSONDecodeError:
        return None
    return value if isinstance(value, dict) else None


async def dsqa_llm_f1(
    judge_client: CodexSubscriptionClient, question: str, reference: str, candidate: str
) -> tuple[float, dict[str, Any], str]:
    reference_items = split_answer_items(reference)
    prompt = DSQA_MATCH_TEMPLATE.format(
        question=question,
        reference_items=json.dumps(reference_items, ensure_ascii=False),
        candidate=candidate,
    )
    grading = await generate_plain_text(judge_client, prompt)
    parsed = extract_json_object(grading)
    if not parsed:
        score, details = dsqa_f1(reference, candidate)
        return score, {**details, "fallback": "deterministic"}, grading[:1000]
    reference_matches = parsed.get("reference_matches")
    candidate_judgements = parsed.get("candidate_judgements")
    if not isinstance(reference_matches, list) or not isinstance(candidate_judgements, list):
        score, details = dsqa_f1(reference, candidate)
        return score, {**details, "fallback": "deterministic"}, grading[:1000]
    matched = sum(1 for row in reference_matches if isinstance(row, dict) and row.get("correct") is True)
    correct_candidates = sum(
        1 for row in candidate_judgements if isinstance(row, dict) and row.get("matches_any_reference_item") is True
    )
    total_candidates = len(candidate_judgements)
    total_reference = len(reference_matches)
    precision = correct_candidates / total_candidates if total_candidates else 0.0
    recall = matched / total_reference if total_reference else 0.0
    f1 = 0.0 if precision + recall == 0 else 2 * precision * recall / (precision + recall)
    return f1, {
        "precision": precision,
        "recall": recall,
        "reference_matches": reference_matches,
        "candidate_judgements": candidate_judgements,
    }, grading[:1000]


def dsqa_f1(reference: str, candidate: str) -> tuple[float, dict[str, Any]]:
    reference_items = split_answer_items(reference)
    candidate_items = split_answer_items(candidate)
    reference_normalized = {normalize_answer_item(item) for item in reference_items}
    candidate_normalized = {normalize_answer_item(item) for item in candidate_items}
    reference_normalized.discard("")
    candidate_normalized.discard("")
    if not reference_normalized:
        return 0.0, {"error": "empty reference"}
    matches = reference_normalized & candidate_normalized
    precision = len(matches) / len(candidate_normalized) if candidate_normalized else 0.0
    recall = len(matches) / len(reference_normalized)
    f1 = 0.0 if precision + recall == 0 else 2 * precision * recall / (precision + recall)
    return f1, {
        "precision": precision,
        "recall": recall,
        "matched_items": sorted(matches),
        "reference_items": sorted(reference_normalized),
        "candidate_items": sorted(candidate_normalized),
    }


async def score_result(
    item: dict[str, Any], candidate: str, judge_client: CodexSubscriptionClient
) -> tuple[float, bool, str, dict[str, Any]]:
    if item["dataset"] == "deepsearchqa":
        score, details, reason = await dsqa_llm_f1(judge_client, item["problem"], item["answer"], candidate)
        correct = score >= 0.999
        return score, correct, reason, details
    correct, reason = await exact_judge(judge_client, item["problem"], item["answer"], candidate)
    return 1.0 if correct else 0.0, correct, reason, {}


async def run_question(
    item: dict[str, Any],
    backend: str,
    args: argparse.Namespace,
    judge_client: CodexSubscriptionClient,
    search_backend: SearchBackend,
) -> dict[str, Any]:
    started = time.perf_counter()
    fetch_backend = FetchBackend(backend, Path(args.cli), Path(args.cache_dir), args.fetch_timeout, args.refresh_fetch)
    client = CodexSubscriptionClient(
        model=args.model,
        context_window_tokens=args.context_window_tokens,
        reasoning_effort=args.effort,
        max_tokens=args.max_tokens,
    )
    tools = [make_search_tool(search_backend), make_fetch_tool(fetch_backend)]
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
            "with no explanation, citations, uncertainty language, or extra text. For set answers, separate items with commas."
        ),
    )
    try:
        finish, history, metadata = await agent.run(item["problem"])
        candidate = finish.answer.strip() if finish is not None else ""
        score, correct, judge_reason, score_details = await score_result(item, candidate, judge_client)
        tool_uses = {name: sum(getattr(entry, "num_uses", 1) for entry in entries) for name, entries in metadata.items()}
        return {
            "id": item["id"],
            "dataset": item["dataset"],
            "backend": backend,
            "question": item["problem"],
            "reference_answer": item["answer"],
            "candidate_answer": candidate,
            "score": score,
            "correct": correct,
            "judge_reason": judge_reason,
            "score_details": score_details,
            "turns": len(history),
            "tool_uses": tool_uses,
            "latency": time.perf_counter() - started,
        }
    except Exception as exc:
        return {
            "id": item["id"],
            "dataset": item["dataset"],
            "backend": backend,
            "question": item["problem"],
            "reference_answer": item["answer"],
            "candidate_answer": "",
            "score": 0.0,
            "correct": False,
            "error": repr(exc),
            "latency": time.perf_counter() - started,
        }


def summarize(results: list[dict[str, Any]]) -> dict[str, Any]:
    summary: dict[str, Any] = {}
    backends = sorted({row["backend"] for row in results})
    datasets = sorted({row["dataset"] for row in results})
    for backend in backends:
        backend_rows = [row for row in results if row["backend"] == backend]
        dataset_scores = {}
        for dataset in datasets:
            rows = [row for row in backend_rows if row["dataset"] == dataset]
            if rows:
                dataset_scores[dataset] = sum(float(row.get("score", 0.0)) for row in rows) / len(rows)
        summary[backend] = {
            "dataset_scores": dataset_scores,
            "aa_style_index": sum(dataset_scores.values()) / len(dataset_scores) * 100 if dataset_scores else 0.0,
            "tasks": len(backend_rows),
        }
    return summary


async def run(args: argparse.Namespace) -> None:
    dataset_names = [part.strip() for part in args.datasets.split(",") if part.strip()]
    cache_dir = Path(args.cache_dir)
    all_items = []
    for dataset in dataset_names:
        all_items.extend(await load_dataset(dataset, args.limit_per_dataset, args.seed, cache_dir / "datasets"))
    judge_client = CodexSubscriptionClient(
        model=args.model,
        context_window_tokens=args.context_window_tokens,
        reasoning_effort=args.effort,
        max_tokens=4096,
    )
    search_client = CodexSubscriptionClient(
        model=args.model,
        context_window_tokens=args.context_window_tokens,
        reasoning_effort="low",
        max_tokens=4096,
    )
    search_backend = SearchBackend(search_client, cache_dir, args.refresh_search, args.search_concurrency,
                                   mode=args.search_mode)
    output_path = Path(args.output)
    if args.restart and output_path.exists():
        output_path.unlink()
    output_path.parent.mkdir(parents=True, exist_ok=True)
    semaphore = asyncio.Semaphore(args.concurrency)
    results: list[dict[str, Any]] = []

    async def bounded(item: dict[str, Any], backend: str) -> dict[str, Any]:
        async with semaphore:
            return await run_question(item, backend, args, judge_client, search_backend)

    completed_keys: set[tuple[str, str]] = set()
    if output_path.exists() and not args.restart:
        with output_path.open(encoding="utf-8") as existing:
            for line in existing:
                try:
                    row = json.loads(line)
                except json.JSONDecodeError:
                    continue
                completed_keys.add((str(row.get("backend")), str(row.get("id"))))

    with output_path.open("a", encoding="utf-8", newline="\n") as output:
        jobs = [
            (item, backend)
            for backend in args.backends.split(",")
            for item in all_items
            if (backend, item["id"]) not in completed_keys
        ]
        print(f"running {len(jobs)} jobs; skipping {len(completed_keys)} completed", flush=True)
        for future in asyncio.as_completed([bounded(item, backend) for item, backend in jobs]):
            result = await future
            results.append(result)
            output.write(json.dumps(result, ensure_ascii=False) + "\n")
            output.flush()
            print(
                f"{result['backend']} {result['id']}: score={result.get('score', 0):.3f} "
                f"candidate={str(result.get('candidate_answer', result.get('error', '')))[:100]}",
                flush=True,
            )
    all_output_rows: list[dict[str, Any]] = []
    if output_path.exists():
        with output_path.open(encoding="utf-8") as completed_output:
            for line in completed_output:
                try:
                    all_output_rows.append(json.loads(line))
                except json.JSONDecodeError:
                    pass
    summary = summarize(all_output_rows or results)
    summary_path = output_path.with_suffix(".summary.json")
    summary_path.write_text(json.dumps(summary, indent=2, ensure_ascii=False), encoding="utf-8")
    print(json.dumps(summary, indent=2, ensure_ascii=False), flush=True)


def main() -> None:
    if sys.stdout.encoding and sys.stdout.encoding.lower() != "utf-8":
        sys.stdout.reconfigure(encoding="utf-8", errors="replace")
    parser = argparse.ArgumentParser()
    parser.add_argument("--datasets", default="deepsearchqa,browsecomp,omniscience")
    parser.add_argument("--limit-per-dataset", type=int, default=2)
    parser.add_argument("--seed", type=int, default=17)
    parser.add_argument("--backends", default="microcodex,trafilatura")
    parser.add_argument("--output", default="benchmarks/results/aa-style-agentic.jsonl")
    parser.add_argument("--cache-dir", default="benchmarks/cache-agentic")
    parser.add_argument("--cli", default=str(DEFAULT_CLI))
    parser.add_argument("--model", default="gpt-5.6-luna")
    parser.add_argument("--effort", default="medium")
    parser.add_argument("--context-window-tokens", type=int, default=400_000)
    parser.add_argument("--max-tokens", type=int, default=127_999)
    parser.add_argument("--max-turns", type=int, default=25)
    parser.add_argument("--fetch-timeout", type=float, default=15.0)
    parser.add_argument("--concurrency", type=int, default=1)
    parser.add_argument("--search-concurrency", type=int, default=2)
    parser.add_argument("--search-mode", choices=["oracle", "fusion"], default="oracle",
                        help="oracle: fixed Codex native search; fusion: query expansion plus multi-engine RRF fusion")
    parser.add_argument("--refresh-search", action="store_true")
    parser.add_argument("--refresh-fetch", action="store_true")
    parser.add_argument("--restart", action="store_true", help="ignore existing output rows and rerun all jobs")
    args = parser.parse_args()
    asyncio.run(run(args))


if __name__ == "__main__":
    main()
