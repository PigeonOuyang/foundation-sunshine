#!/usr/bin/env python3
"""Append the newest upstream Foundation Sunshine release note reachable from a fork commit.

usage: upstream-release-notes.py --fork OWNER/REPO --upstream OWNER/REPO --commit SHA
       [--output FILE] [--state-output FILE]
Uses the GitHub CLI (`gh api`) and requires GH_TOKEN in the environment.
"""
import argparse
import json
import subprocess
import sys


def gh(*args: str) -> str | None:
    result = subprocess.run(["gh", *args], capture_output=True, text=True)
    if result.returncode != 0:
        return None
    return result.stdout.strip()


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("--fork", required=True)
    parser.add_argument("--upstream", required=True)
    parser.add_argument("--commit", required=True)
    parser.add_argument("--output")
    parser.add_argument("--state-output")
    args = parser.parse_args()

    raw = gh("api", f"repos/{args.upstream}/releases?per_page=20")
    releases = []
    if raw:
        try:
            releases = json.loads(raw)
        except json.JSONDecodeError:
            releases = []

    selected = None
    fallback = None
    for release in releases:
        if release.get("draft"):
            continue
        if fallback is None:
            fallback = release
        tag = release.get("tag_name", "")
        if not tag:
            continue
        tag_commit = gh("api", f"repos/{args.upstream}/commits/{tag}", "--jq", ".sha")
        if not tag_commit:
            continue
        status = gh("api", f"repos/{args.fork}/compare/{tag_commit}...{args.commit}", "--jq", ".status")
        if status in ("ahead", "identical"):
            selected = release
            break

    if selected is None:
        selected = next(
            (release for release in releases if not release.get("draft") and not release.get("prerelease")),
            fallback,
        )

    if args.state_output:
        with open(args.state_output, "w", encoding="utf-8") as handle:
            handle.write(f"tag={selected.get('tag_name', '') if selected else ''}\n")
            handle.write(f"prerelease={'true' if selected and selected.get('prerelease') else 'false'}\n")

    if selected is None:
        if args.output:
            with open(args.output, "w", encoding="utf-8"):
                pass
        print("no upstream release found")
        return 0

    tag = selected.get("tag_name", "")
    if args.output:
        body = (selected.get("body") or "").strip()
        html_url = selected.get("html_url") or f"https://github.com/{args.upstream}/releases/tag/{tag}"
        lines = [
            f"## 上游更新说明（Foundation Sunshine {tag}）",
            "",
            f"来源：[{args.upstream} {tag}]({html_url})",
            "",
            body if body else "上游未提供文字 Release Note。",
            "",
        ]
        with open(args.output, "w", encoding="utf-8") as handle:
            handle.write("\n".join(lines))
    print(f"selected upstream release: {tag}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
