#!/usr/bin/env python3
"""Run MicroCodex webfetch on the Webis combined content-extraction benchmark."""
import argparse
import concurrent.futures
import json
import os
import re
import subprocess
import tempfile
import time
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
CLI = ROOT / "build" / "webfetch-cli.exe"
BASE = Path("C:/Users/Administrator/repos/webis-content-extraction-benchmark/datasets/combined")
RESULT_DIR = ROOT / "benchmarks" / "results"


def env_path():
    env = os.environ.copy()
    env["PATH"] = r"C:\tools\msys64\ucrt64\bin;C:\tools\msys64\usr\bin;" + env.get("PATH", "")
    return env


def markdown_to_text(text):
    text = re.sub(r'!\[[^\]]*\]\([^)]*\)', ' ', text or '')
    text = re.sub(r'\[([^\]]+)\]\((?:https?://[^)\s]+|[^)]*)\)', r'\1', text)
    text = re.sub(r'<[^>]+>', ' ', text)
    text = re.sub(r'(?m)^\s{0,3}#{1,6}\s*', '', text)
    text = re.sub(r'(?m)^\s*>\s?', '', text)
    text = re.sub(r'(?m)^\s*[-*+]\s+', '', text)
    text = re.sub(r'(?m)^\s*\d+[.)]\s+', '', text)
    return text.replace('**', '').replace('__', '').replace('`', '')


def extract_one(job):
    page_id, dataset, url, html_path = job
    try:
        cp = subprocess.run(
            [str(CLI), "--html-file", html_path, url or "https://example.com/"],
            capture_output=True,
            text=True,
            encoding="utf-8",
            errors="replace",
            timeout=10,
            env=env_path(),
        )
        return page_id, dataset, cp.stdout if cp.returncode == 0 else ""
    except Exception:
        return page_id, dataset, ""


def scorer():
    from rouge_score import rouge_scorer, tokenizers

    class Tokenizer(tokenizers.Tokenizer):
        def tokenize(self, text):
            return text.strip().split()

    return rouge_scorer.RougeScorer(["rougeLsum"], use_stemmer=False, split_summaries=True, tokenizer=Tokenizer())


def score_one(job):
    page_id, dataset, target, output = job
    pred = markdown_to_text(output)
    if not target.strip() or not pred.strip():
        precision = recall = f1 = 0.0
        if not target.strip():
            recall = 1.0
            if not pred.strip():
                precision = f1 = 1.0
    else:
        result = scorer().score(target, pred)["rougeLsum"]
        precision, recall, f1 = result.precision, result.recall, result.fmeasure
    return {"page_id": page_id, "dataset": dataset, "precision": precision, "recall": recall, "f1": f1, "empty": not bool(output)}


def load_dataset(dataset):
    truth = {}
    truth_path = BASE / "ground-truth" / f"{dataset}.jsonl"
    with open(truth_path, encoding="utf-8") as handle:
        for line in handle:
            row = json.loads(line)
            truth[row["page_id"]] = row
    jobs = []
    html_dir = BASE / "html" / dataset
    for path in html_dir.glob("*.html"):
        page_id = path.stem
        if page_id in truth:
            jobs.append((page_id, dataset, truth[page_id].get("url"), str(path)))
    return truth, jobs


def evaluate(dataset, workers=16, limit=None):
    started = time.time()
    truth, jobs = load_dataset(dataset)
    if limit:
        jobs = jobs[:limit]
    with concurrent.futures.ThreadPoolExecutor(workers) as pool:
        extracted = list(pool.map(extract_one, jobs))

    score_jobs = [(page_id, ds, truth[page_id].get("plaintext") or "", output) for page_id, ds, output in extracted]
    with concurrent.futures.ProcessPoolExecutor(max_workers=min(8, workers)) as pool:
        rows = list(pool.map(score_one, score_jobs, chunksize=4))

    def avg(key):
        return sum(row[key] for row in rows) / len(rows) if rows else 0.0

    out = {
        "benchmark": "Webis combined content extraction benchmark",
        "dataset": dataset,
        "samples": len(rows),
        "metric": "ROUGE-Lsum F1; Markdown normalized to plain text before scoring",
        "precision": avg("precision"),
        "recall": avg("recall"),
        "f1": avg("f1"),
        "empty_outputs": sum(row["empty"] for row in rows),
        "seconds": time.time() - started,
        "rows": rows,
    }
    RESULT_DIR.mkdir(parents=True, exist_ok=True)
    path = RESULT_DIR / f"webis-{dataset}-microcodex.json"
    tmp = path.with_suffix(".json.tmp")
    tmp.write_text(json.dumps(out, ensure_ascii=False), encoding="utf-8")
    os.replace(tmp, path)
    print(dataset, "n", len(rows), "p", round(out["precision"], 4), "r", round(out["recall"], 4), "f1", round(out["f1"], 4), "empty", out["empty_outputs"], "sec", round(out["seconds"], 1), flush=True)


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("datasets", nargs="*", default=["cetd", "cleaneval", "cleanportaleval", "dragnet", "google-trends-2017", "l3s-gn1", "readability", "scrapinghub"])
    parser.add_argument("--workers", type=int, default=16)
    parser.add_argument("--limit", type=int)
    args = parser.parse_args()
    for dataset in args.datasets:
        evaluate(dataset, args.workers, args.limit)


if __name__ == "__main__":
    main()
