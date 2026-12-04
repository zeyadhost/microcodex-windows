#!/usr/bin/env python3
"""Run MicroCodex webfetch against WebMainBench JSONL and score ROUGE-N F1."""
import argparse
import concurrent.futures
import json
import os
from collections import Counter
from pathlib import Path
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[1]
CLI = ROOT / "build" / "webfetch-cli.exe"
DEFAULT_DATA = Path("C:/Users/Administrator/repos/WebMainBench/data/WebMainBench_545.jsonl")
OUT = ROOT / "benchmarks" / "results" / "webmainbench-microcodex.json"


def env_path():
    env = os.environ.copy()
    env["PATH"] = r"C:\tools\msys64\ucrt64\bin;C:\tools\msys64\usr\bin;" + env.get("PATH", "")
    return env


def extract_one(row):
    html = row.get("html") or ""
    url = row.get("url") or "https://example.com/"
    with tempfile.NamedTemporaryFile("w", encoding="utf-8", suffix=".html", delete=False) as handle:
        handle.write(html)
        path = handle.name
    try:
        cp = subprocess.run(
            [str(CLI), "--html-file", path, url],
            capture_output=True,
            text=True,
            encoding="utf-8",
            errors="replace",
            timeout=10,
            env=env_path(),
        )
        return cp.stdout if cp.returncode == 0 else ""
    except Exception:
        return ""
    finally:
        try:
            os.unlink(path)
        except OSError:
            pass


def ngrams(tokens, n):
    return Counter(tuple(tokens[i:i + n]) for i in range(len(tokens) - n + 1))


def rouge_n(target, prediction, n=5):
    target = (target or "").strip()
    prediction = (prediction or "").strip()
    if not target and not prediction:
        return 1.0, 1.0, 1.0
    if not target or not prediction:
        return 0.0, 0.0, 0.0
    import jieba
    target_tokens = list(jieba.lcut(target))
    prediction_tokens = list(jieba.lcut(prediction))
    target_ngrams = ngrams(target_tokens, n)
    prediction_ngrams = ngrams(prediction_tokens, n)
    overlap = sum((target_ngrams & prediction_ngrams).values())
    precision = overlap / sum(prediction_ngrams.values()) if prediction_ngrams else 0.0
    recall = overlap / sum(target_ngrams.values()) if target_ngrams else 0.0
    f1 = 2 * precision * recall / (precision + recall) if precision + recall else 0.0
    return precision, recall, f1


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--data", default=str(DEFAULT_DATA))
    parser.add_argument("--limit", type=int)
    parser.add_argument("--workers", type=int, default=12)
    args = parser.parse_args()

    rows = []
    with open(args.data, encoding="utf-8") as handle:
        for line in handle:
            if line.strip():
                rows.append(json.loads(line))
            if args.limit and len(rows) >= args.limit:
                break

    def work(row):
        pred = extract_one(row)
        precision, recall, f1 = rouge_n(row.get("groundtruth_content") or "", pred)
        return {
            "track_id": row.get("track_id"),
            "url": row.get("url"),
            "level": (row.get("meta") or {}).get("level"),
            "language": (row.get("meta") or {}).get("language"),
            "precision": precision,
            "recall": recall,
            "f1": f1,
            "output_chars": len(pred),
        }

    with concurrent.futures.ThreadPoolExecutor(args.workers) as pool:
        results = list(pool.map(work, rows))

    def avg(key, subset=None):
        subset = results if subset is None else subset
        return sum(row[key] for row in subset) / len(subset) if subset else 0.0

    by_level = {}
    for level in sorted({row["level"] for row in results if row["level"]}):
        subset = [row for row in results if row["level"] == level]
        by_level[level] = {"n": len(subset), "precision": avg("precision", subset), "recall": avg("recall", subset), "f1": avg("f1", subset)}

    summary = {
        "benchmark": "WebMainBench",
        "dataset": str(args.data),
        "samples": len(results),
        "metric": "ROUGE-5 F1 using jieba tokenization; MicroCodex output is already Markdown",
        "precision": avg("precision"),
        "recall": avg("recall"),
        "f1": avg("f1"),
        "by_level": by_level,
        "empty_outputs": sum(1 for row in results if not row["output_chars"]),
        "rows": results,
    }
    OUT.parent.mkdir(parents=True, exist_ok=True)
    OUT.write_text(json.dumps(summary, ensure_ascii=False, indent=2), encoding="utf-8")
    print(json.dumps({k: v for k, v in summary.items() if k != "rows"}, ensure_ascii=False, indent=2))


if __name__ == "__main__":
    main()
