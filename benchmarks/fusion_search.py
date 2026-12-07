# SPDX-License-Identifier: Apache-2.0
"""Multi-engine fusion search with query expansion.

One logical search call fans out as: expand the query into diverse
rephrasings, run every sub-query against every configured engine in
parallel, then merge all ranked lists with reciprocal rank fusion.
Engines are optional and fail-soft: whatever keys exist in the
environment join the fusion, and an engine that errors or times out
contributes nothing.
"""

from __future__ import annotations

import asyncio
import os
import urllib.parse
import uuid

import httpx

RRF_K = 60
ENGINE_TIMEOUT = 30.0

KEYED_ENGINES = {}
# populated below after the adapter definitions


def normalize_url(url: str) -> str:
    try:
        parts = urllib.parse.urlsplit(url.strip())
    except ValueError:
        return url.strip().lower()
    host = parts.netloc.lower()
    if host.startswith("www."):
        host = host[4:]
    path = parts.path.rstrip("/") or "/"
    return host + path


def rrf_fuse(result_lists: list[list[dict[str, str]]], limit: int = 10, k: int = RRF_K) -> list[dict[str, str]]:
    """Reciprocal rank fusion over several ranked result lists.

    A result's score is the sum of 1/(k+rank) across every list it appears
    in, so consensus across engines and sub-queries beats a single high
    rank in one list. First-seen metadata wins for display.
    """
    scores: dict[str, float] = {}
    best: dict[str, dict[str, str]] = {}
    urls: dict[str, str] = {}
    for results in result_lists:
        for rank, item in enumerate(results):
            key = normalize_url(item.get("url", ""))
            if not key or key in ("", "/"):
                continue
            scores[key] = scores.get(key, 0.0) + 1.0 / (k + rank + 1)
            if key not in best:
                best[key] = item
                urls[key] = item.get("url", "")
    ordered = sorted(scores, key=lambda x: scores[x], reverse=True)[:limit]
    out = []
    for key in ordered:
        item = best[key]
        out.append({
            "title": item.get("title", ""),
            "url": urls[key],
            "description": item.get("description", ""),
        })
    return out


# ---------------------------------------------------------------- engines

async def brave_search(query: str, api_key: str) -> list[dict[str, str]]:
    async with httpx.AsyncClient(timeout=ENGINE_TIMEOUT) as client:
        response = await client.get(
            "https://api.search.brave.com/res/v1/web/search",
            params={"q": query, "count": 10},
            headers={"X-Subscription-Token": api_key, "Accept": "application/json"},
        )
        response.raise_for_status()
        data = response.json()
    return [
        {"title": r.get("title", ""), "url": r.get("url", ""), "description": r.get("description", "")}
        for r in (data.get("web") or {}).get("results", [])
        if r.get("url")
    ]


async def exa_search(query: str, api_key: str) -> list[dict[str, str]]:
    async with httpx.AsyncClient(timeout=ENGINE_TIMEOUT) as client:
        response = await client.post(
            "https://api.exa.ai/search",
            json={"query": query, "numResults": 10},
            headers={"x-api-key": api_key, "Content-Type": "application/json"},
        )
        response.raise_for_status()
        data = response.json()
    return [
        {"title": r.get("title", ""), "url": r.get("url", ""), "description": ""}
        for r in data.get("results", [])
        if r.get("url")
    ]


async def serper_search(query: str, api_key: str) -> list[dict[str, str]]:
    async with httpx.AsyncClient(timeout=ENGINE_TIMEOUT) as client:
        response = await client.post(
            "https://google.serper.dev/search",
            json={"q": query, "num": 10},
            headers={"X-API-KEY": api_key, "Content-Type": "application/json"},
        )
        response.raise_for_status()
        data = response.json()
    return [
        {"title": r.get("title", ""), "url": r.get("link", ""), "description": r.get("snippet", "")}
        for r in data.get("organic", [])
        if r.get("link")
    ]


async def tavily_search(query: str, api_key: str) -> list[dict[str, str]]:
    async with httpx.AsyncClient(timeout=ENGINE_TIMEOUT) as client:
        response = await client.post(
            "https://api.tavily.com/search",
            json={"query": query, "max_results": 10, "search_depth": "advanced"},
            headers={"Authorization": "Bearer " + api_key, "Content-Type": "application/json"},
        )
        response.raise_for_status()
        data = response.json()
    return [
        {"title": r.get("title", ""), "url": r.get("url", ""), "description": r.get("content", "")[:300]}
        for r in data.get("results", [])
        if r.get("url")
    ]


async def searxng_search(query: str, base_url: str) -> list[dict[str, str]]:
    """Local SearXNG metasearch: itself a multi-engine fanout, no keys."""
    async with httpx.AsyncClient(timeout=ENGINE_TIMEOUT) as client:
        response = await client.get(
            base_url.rstrip("/") + "/search",
            params={"q": query, "format": "json"},
        )
        response.raise_for_status()
        data = response.json()
    return [
        {"title": r.get("title", ""), "url": r.get("url", ""), "description": r.get("content", "")[:300]}
        for r in data.get("results", [])
        if r.get("url")
    ][:10]


KEYED_ENGINES = {
    "brave": ("BRAVE_API_KEY", brave_search),
    "exa": ("EXA_API_KEY", exa_search),
    "serper": ("SERPER_API_KEY", serper_search),
    "tavily": ("TAVILY_API_KEY", tavily_search),
}


def configured_engines() -> dict:
    """Every usable engine: keyed ones with a key in the environment, plus
    the local SearXNG instance (keyless; fails fast and soft when absent)."""
    out = {}
    for name, (env_var, fn) in KEYED_ENGINES.items():
        key = os.environ.get(env_var, "").strip()
        if key:
            out[name] = (key, fn)
    out["searxng"] = (os.environ.get("SEARXNG_URL", "http://localhost:8085"), searxng_search)
    return out


# ------------------------------------------------------- query expansion

EXPANSION_PROMPT = (
    "You generate search query variations for a research agent. Given one query, "
    "output exactly 3 alternative phrasings that approach the same information need "
    "from different angles: different word order, entity spellings or synonyms, added "
    "context terms, or a more specific/narrower form. Keep each under 120 characters. "
    "Output ONLY the 3 queries, one per line, no numbering, no commentary.\n\n"
    "Query: {query}"
)


async def codex_completion(prompt: str, client, max_tokens: int = 500) -> str:
    """Plain Codex responses completion without tools, for expansion."""
    payload = {
        "model": client.model_slug,
        "input": [{"role": "user", "content": [{"type": "input_text", "text": prompt}]}],
        "max_output_tokens": max_tokens,
        "reasoning": {"effort": "low"},
        "store": False,
        "stream": True,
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
        async with http_client.stream("POST", client._endpoint, json=payload, headers=headers) as response:
            if response.status_code < 200 or response.status_code >= 300:
                body = (await response.aread())[:500].decode("utf-8", "replace")
                raise RuntimeError(f"codex completion HTTP {response.status_code}: {body}")
            async for item in client._sse_data_items(response):
                if item.get("type") == "response.output_text.done":
                    text = item.get("text", "") or text
                elif item.get("type") == "response.output_text.delta":
                    deltas.append(item.get("delta", ""))
    return text or "".join(deltas)


async def expand_query(query: str, client, count: int = 3) -> list[str]:
    """Diverse rephrasings of the query; empty list when expansion fails."""
    try:
        text = await codex_completion(EXPANSION_PROMPT.format(query=query), client)
        lines = [ln.strip().strip('"').lstrip("0123456789.-) ") for ln in text.strip().splitlines()]
        alts = [ln for ln in lines if ln and ln.lower() != query.strip().lower()][:count]
        return alts
    except Exception:
        return []


# ---------------------------------------------------------------- fusion

async def fusion_search(
    query: str,
    codex_client,
    codex_search_fn,
    engines: dict | None = None,
    expand: bool = True,
    limit: int = 10,
) -> tuple[list[dict[str, str]], list[str]]:
    """One logical search: expand, fan out across engines, fuse.

    codex_search_fn is the existing native oracle coroutine. engines maps
    name -> (api_key, async search function). Returns (results, sub_queries).
    Never raises for engine failures; raises only when every source failed.
    """
    if engines is None:
        engines = configured_engines()

    sub_queries = [query]
    if expand:
        alts = await expand_query(query, codex_client)
        sub_queries += alts

    async def run_codex(q: str):
        try:
            results, _queries = await codex_search_fn(q, codex_client)
            return results
        except Exception as exc:
            import sys as _s
            print("codex engine error:", str(exc)[:200], file=_s.stderr)
            return []

    async def run_keyed(fn, key: str, q: str):
        try:
            return await fn(q, key)
        except Exception:
            return []

    tasks = []
    for q in sub_queries:
        tasks.append(run_codex(q))
        for _name, (key, fn) in engines.items():
            tasks.append(run_keyed(fn, key, q))
    lists = await asyncio.gather(*tasks)
    nonempty = [lst for lst in lists if lst]
    if not nonempty:
        raise RuntimeError("fusion search: every engine and sub-query failed")
    return rrf_fuse(nonempty, limit=limit), sub_queries
