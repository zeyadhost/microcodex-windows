# SPDX-FileCopyrightText: 2026 Paolo Anzani
# SPDX-License-Identifier: Apache-2.0
"""Stirrup client for a ChatGPT/Codex subscription account.

The public OpenAI Responses endpoint accepts ordinary API keys and non-streaming
responses. Codex subscription accounts instead use the ChatGPT backend endpoint,
OAuth credentials stored in ~/.codex/auth.json, and require SSE streaming. This
adapter preserves Stirrup's OpenResponsesClient conversion/parsing behavior while
replacing only the transport and credential handling.

Example:
    client = CodexSubscriptionClient(
        model="gpt-5.6-luna",
        reasoning_effort="medium",
        context_window_tokens=400_000,
    )
"""

from __future__ import annotations

import asyncio
import base64
import json
import os
import time
import uuid
from collections.abc import AsyncIterator
from datetime import UTC, datetime
from pathlib import Path
from typing import Any

import httpx
from openai.types.responses import Response

from stirrup.clients.open_responses_client import OpenResponsesClient

DEFAULT_ENDPOINT = "https://chatgpt.com/backend-api/codex/responses"
DEFAULT_ISSUER = "https://auth.openai.com"
DEFAULT_CLIENT_ID = "app_EMoamEEZ73f0CkXaXp7hrann"


def default_credentials_path() -> Path:
    codex_home = os.environ.get("CODEX_HOME")
    if codex_home:
        return Path(codex_home) / "auth.json"
    return Path.home() / ".codex" / "auth.json"


def _jwt_payload(token: str) -> dict[str, Any]:
    parts = token.split(".")
    if len(parts) != 3:
        return {}
    try:
        padded = parts[1] + "=" * (-len(parts[1]) % 4)
        return json.loads(base64.urlsafe_b64decode(padded.encode("ascii")))
    except (ValueError, UnicodeDecodeError):
        return {}


def _account_id_from_id_token(id_token: str) -> str | None:
    auth = _jwt_payload(id_token).get("https://api.openai.com/auth")
    if not isinstance(auth, dict):
        return None
    account_id = auth.get("chatgpt_account_id")
    return account_id if isinstance(account_id, str) and account_id else None


def _load_auth(path: Path) -> dict[str, Any]:
    with path.open("r", encoding="utf-8") as file:
        auth = json.load(file)
    tokens = auth.get("tokens")
    if not isinstance(tokens, dict):
        raise ValueError(f"{path} does not contain Codex OAuth tokens")
    for name in ("access_token", "id_token", "refresh_token"):
        if not isinstance(tokens.get(name), str) or not tokens[name]:
            raise ValueError(f"{path} has no usable {name}")
    return auth


def _save_auth(path: Path, auth: dict[str, Any]) -> None:
    temporary = path.with_suffix(path.suffix + ".tmp")
    with temporary.open("w", encoding="utf-8", newline="\n") as file:
        json.dump(auth, file, indent=2)
        file.write("\n")
    os.replace(temporary, path)


def _access_token_expiration(token: str) -> int | None:
    expires = _jwt_payload(token).get("exp")
    return expires if isinstance(expires, int) else None


class CodexSubscriptionClient(OpenResponsesClient):
    """OpenResponsesClient transport for Codex ChatGPT-account OAuth.

    The backend requires ``stream=true``. A final ``response.completed`` SSE
    item still contains the complete Responses object, so the inherited Stirrup
    parser can operate unchanged. ``store`` is forced to false and encrypted
    reasoning is replayed locally because subscription transport does not expose
    API-key-style stored continuation state.
    """

    def __init__(
        self,
        model: str = "gpt-5.6-luna",
        max_tokens: int = 64_000,
        *,
        context_window_tokens: int,
        reasoning_effort: str | None = "medium",
        credentials_path: str | os.PathLike[str] | None = None,
        endpoint: str = DEFAULT_ENDPOINT,
        issuer: str = DEFAULT_ISSUER,
        oauth_client_id: str = DEFAULT_CLIENT_ID,
        timeout: float = 120.0,
        instructions: str | None = None,
    ) -> None:
        super().__init__(
            model=model,
            max_tokens=max_tokens,
            context_window_tokens=context_window_tokens,
            api_key="codex-subscription-oauth",
            reasoning_effort=reasoning_effort,
            encrypted_reasoning=True,
            timeout=timeout,
            max_retries=0,
            instructions=instructions,
        )
        self._credentials_path = Path(credentials_path) if credentials_path else default_credentials_path()
        self._endpoint = endpoint
        self._issuer = issuer.rstrip("/")
        self._oauth_client_id = oauth_client_id
        self._timeout = timeout
        self._session_id = str(uuid.uuid4())
        self._credential_lock = asyncio.Lock()

    def _load_credentials(self) -> tuple[dict[str, Any], dict[str, Any]]:
        auth = _load_auth(self._credentials_path)
        return auth, auth["tokens"]

    async def _refresh_credentials(self, client: httpx.AsyncClient) -> tuple[str, str]:
        async with self._credential_lock:
            auth, tokens = self._load_credentials()
            access_expiration = _access_token_expiration(tokens["access_token"])
            now = int(time.time())
            if access_expiration is None or access_expiration > now + 60:
                return tokens["access_token"], tokens.get("account_id") or _account_id_from_id_token(tokens["id_token"]) or ""

            response = await client.post(
                self._issuer + "/oauth/token",
                json={
                    "client_id": self._oauth_client_id,
                    "grant_type": "refresh_token",
                    "refresh_token": tokens["refresh_token"],
                },
                timeout=30,
            )
            if response.status_code < 200 or response.status_code >= 300:
                raise RuntimeError(f"Codex OAuth refresh returned HTTP {response.status_code}")
            payload = response.json()
            access_token = payload.get("access_token")
            if not isinstance(access_token, str) or not access_token:
                raise RuntimeError("Codex OAuth refresh returned no access token")
            tokens["access_token"] = access_token
            if isinstance(payload.get("id_token"), str) and payload["id_token"]:
                tokens["id_token"] = payload["id_token"]
                account_id = _account_id_from_id_token(tokens["id_token"])
                if account_id:
                    tokens["account_id"] = account_id
            if isinstance(payload.get("refresh_token"), str) and payload["refresh_token"]:
                tokens["refresh_token"] = payload["refresh_token"]
            auth["last_refresh"] = datetime.now(UTC).isoformat().replace("+00:00", "Z")
            _save_auth(self._credentials_path, auth)
            return tokens["access_token"], tokens.get("account_id") or ""

    async def _sse_data_items(self, response: httpx.Response) -> AsyncIterator[dict[str, Any]]:
        data_lines: list[str] = []
        async for line in response.aiter_lines():
            if line.startswith("data:"):
                data_lines.append(line[5:].lstrip())
                continue
            if line != "":
                continue
            if not data_lines:
                continue
            data = "\n".join(data_lines)
            data_lines.clear()
            if data == "[DONE]":
                return
            try:
                item = json.loads(data)
            except json.JSONDecodeError:
                continue
            if isinstance(item, dict):
                yield item
        if data_lines:
            data = "\n".join(data_lines)
            if data != "[DONE]":
                try:
                    item = json.loads(data)
                except json.JSONDecodeError:
                    return
                if isinstance(item, dict):
                    yield item

    async def _create_response(self, request_kwargs: dict[str, Any]) -> Response:
        payload = dict(request_kwargs)
        payload["stream"] = True
        payload["store"] = False
        include = list(payload.get("include") or [])
        if "reasoning.encrypted_content" not in include:
            include.append("reasoning.encrypted_content")
        payload["include"] = include
        payload.pop("previous_response_id", None)

        request_id = str(uuid.uuid4())
        turn_id = str(uuid.uuid4())
        timeout = httpx.Timeout(self._timeout, connect=30.0)
        async with httpx.AsyncClient(timeout=timeout) as client:
            access_token, account_id = await self._refresh_credentials(client)
            headers = {
                "Authorization": "Bearer " + access_token,
                "Content-Type": "application/json",
                "Accept": "text/event-stream",
                "originator": "codex_cli_rs",
                "session-id": self._session_id,
                "thread-id": self._session_id,
                "x-client-request-id": request_id,
                "x-codex-window-id": self._session_id + ":" + turn_id,
            }
            if account_id:
                headers["ChatGPT-Account-ID"] = account_id

            async with client.stream("POST", self._endpoint, json=payload, headers=headers) as response:
                if response.status_code < 200 or response.status_code >= 300:
                    error_body = (await response.aread())[:1000].decode("utf-8", "replace")
                    raise RuntimeError(f"Codex Responses returned HTTP {response.status_code}: {error_body}")

                completed: dict[str, Any] | None = None
                stream_error: dict[str, Any] | None = None
                async for item in self._sse_data_items(response):
                    item_type = item.get("type")
                    if item_type == "response.completed":
                        candidate = item.get("response")
                        if isinstance(candidate, dict):
                            completed = candidate
                    elif item_type in {"response.failed", "error"}:
                        stream_error = item

        if stream_error is not None:
            raise RuntimeError("Codex Responses stream failed: " + json.dumps(stream_error)[:1000])
        if completed is None:
            raise RuntimeError("Codex Responses stream ended before response.completed")
        return Response.model_validate(completed)
