#!/usr/bin/env python3
"""
Zero-dependency GitHub Release staging & packaging helper for CI.
Uses only Python 3 stdlib so Release workflows transfer build artifacts
directly via Draft GitHub Releases without consuming GitHub Actions
Artifact storage quota.
"""
from __future__ import annotations

import argparse
import gzip
import hashlib
import json
import os
import pathlib
import sys
import time
import urllib.error
import urllib.parse
import urllib.request
import zipfile


def _token() -> str:
    tok = os.environ.get("GITHUB_TOKEN") or os.environ.get("GH_TOKEN") or ""
    if not tok:
        sys.exit("Error: GITHUB_TOKEN environment variable is required")
    return tok


def _repo() -> str:
    repo = os.environ.get("GITHUB_REPOSITORY") or ""
    if not repo:
        sys.exit("Error: GITHUB_REPOSITORY environment variable is required")
    return repo


def _api_json(method: str, url: str, body: dict | None = None) -> tuple[int, dict | list | None]:
    data = json.dumps(body).encode("utf-8") if body is not None else None
    headers = {
        "Authorization": f"Bearer {_token()}",
        "Accept": "application/vnd.github+json",
        "X-GitHub-Api-Version": "2022-11-28",
        "User-Agent": "clever-flash-release-helper",
    }
    if data is not None:
        headers["Content-Type"] = "application/json"
    req = urllib.request.Request(url, data=data, headers=headers, method=method)
    try:
        with urllib.request.urlopen(req, timeout=120) as resp:
            raw = resp.read()
            return resp.status, json.loads(raw.decode("utf-8")) if raw else None
    except urllib.error.HTTPError as e:
        err_body = e.read().decode("utf-8", errors="replace")
        if e.code == 404:
            return 404, None
        sys.exit(f"GitHub API {method} {url} failed ({e.code}): {err_body}")


def _list_releases(repo: str) -> list[dict]:
    _, data = _api_json("GET", f"https://api.github.com/repos/{repo}/releases?per_page=100")
    return data if isinstance(data, list) else []


def _list_assets(repo: str, release_id: str) -> list[dict]:
    _, data = _api_json(
        "GET", f"https://api.github.com/repos/{repo}/releases/{release_id}/assets?per_page=100"
    )
    return data if isinstance(data, list) else []


def _delete_asset(repo: str, asset_id: int) -> None:
    _api_json("DELETE", f"https://api.github.com/repos/{repo}/releases/assets/{asset_id}")


def cmd_ensure_draft(args: argparse.Namespace) -> int:
    repo = _repo()
    tag = args.tag
    for rel in _list_releases(repo):
        if rel.get("tag_name") == tag:
            rid = str(rel["id"])
            print(rid)
            return 0

    payload = {
        "tag_name": tag,
        "name": args.title or f"CleverFlash {tag}",
        "draft": True,
        "prerelease": "-" in tag,
        "generate_release_notes": True,
    }
    if args.commit:
        payload["target_commitish"] = args.commit
    _, created = _api_json("POST", f"https://api.github.com/repos/{repo}/releases", payload)
    if not isinstance(created, dict) or "id" not in created:
        sys.exit(f"Failed to create draft release for {tag}: {created}")
    print(str(created["id"]))
    return 0


def _upload_once(repo: str, release_id: str, file_path: pathlib.Path, asset_name: str) -> dict:
    for a in _list_assets(repo, release_id):
        if a.get("name") == asset_name:
            _delete_asset(repo, int(a["id"]))

    raw = file_path.read_bytes()
    qname = urllib.parse.quote(asset_name, safe="")
    url = f"https://uploads.github.com/repos/{repo}/releases/{release_id}/assets?name={qname}"
    headers = {
        "Authorization": f"Bearer {_token()}",
        "Accept": "application/vnd.github+json",
        "X-GitHub-Api-Version": "2022-11-28",
        "Content-Type": "application/octet-stream",
        "Content-Length": str(len(raw)),
        "User-Agent": "clever-flash-release-helper",
    }
    req = urllib.request.Request(url, data=raw, headers=headers, method="POST")
    with urllib.request.urlopen(req, timeout=300) as resp:
        return json.loads(resp.read().decode("utf-8"))


def cmd_upload(args: argparse.Namespace) -> int:
    repo = _repo()
    src = pathlib.Path(args.file)
    if not src.is_file():
        sys.exit(f"Upload file not found: {src}")
    name = args.name or src.name

    last_err: Exception | None = None
    for attempt in range(1, 5):
        try:
            res = _upload_once(repo, str(args.release_id), src, name)
            print(f"Uploaded {name} ({src.stat().st_size} B) -> asset #{res.get('id')}")
            return 0
        except Exception as e:
            last_err = e
            print(f"Upload attempt {attempt} failed for {name}: {e}", file=sys.stderr)
            time.sleep(2 * attempt)
    sys.exit(f"Failed to upload {name} after retries: {last_err}")


class _NoAuthRedirectHandler(urllib.request.HTTPRedirectHandler):
    def redirect_request(self, req, fp, code, msg, headers, newurl):
        return urllib.request.Request(
            newurl,
            headers={"User-Agent": "clever-flash-release-helper"},
            method="GET",
        )


def _download_asset_bytes(repo: str, asset_id: int) -> bytes:
    url = f"https://api.github.com/repos/{repo}/releases/assets/{asset_id}"
    headers = {
        "Authorization": f"Bearer {_token()}",
        "Accept": "application/octet-stream",
        "X-GitHub-Api-Version": "2022-11-28",
        "User-Agent": "clever-flash-release-helper",
    }
    opener = urllib.request.build_opener(_NoAuthRedirectHandler())
    req = urllib.request.Request(url, headers=headers, method="GET")
    with opener.open(req, timeout=300) as resp:
        return resp.read()


def cmd_download(args: argparse.Namespace) -> int:
    repo = _repo()
    assets = _list_assets(repo, str(args.release_id))
    match = next((a for a in assets if a.get("name") == args.name), None)
    if not match:
        names = [a.get("name") for a in assets]
        sys.exit(f"Asset '{args.name}' not found in release {args.release_id} (available: {names})")

    raw = _download_asset_bytes(repo, int(match["id"]))
    out = pathlib.Path(args.out)
    out.parent.mkdir(parents=True, exist_ok=True)
    if args.gunzip:
        raw = gzip.decompress(raw)
    out.write_bytes(raw)
    print(f"Downloaded {args.name} -> {out} ({len(raw)} B)")
    return 0


def cmd_finalize(args: argparse.Namespace) -> int:
    repo = _repo()
    rid = str(args.release_id)
    drop_names = set(args.delete_asset or [])
    drop_names.add("SHA256SUMS.txt")

    assets = _list_assets(repo, rid)
    for a in assets:
        if a.get("name") in drop_names:
            _delete_asset(repo, int(a["id"]))
            print(f"Deleted staging/old asset: {a.get('name')}")

    remaining = sorted(_list_assets(repo, rid), key=lambda a: str(a.get("name", "")))
    if not remaining:
        sys.exit(f"No release assets remaining on release {rid}")

    lines = []
    for a in remaining:
        nm = str(a["name"])
        data = _download_asset_bytes(repo, int(a["id"]))
        digest = hashlib.sha256(data).hexdigest()
        lines.append(f"{digest}  {nm}")
    sums_text = "\n".join(lines) + "\n"
    print("SHA256SUMS.txt:\n" + sums_text)

    tmp_sums = pathlib.Path("SHA256SUMS.txt")
    tmp_sums.write_text(sums_text, encoding="utf-8")
    _upload_once(repo, rid, tmp_sums, "SHA256SUMS.txt")

    if args.publish:
        patch_payload: dict[str, object] = {"draft": False}
        _, rel_info = _api_json("GET", f"https://api.github.com/repos/{repo}/releases/{rid}")
        if isinstance(rel_info, dict) and not (rel_info.get("body") or "").strip():
            tag_name = str(rel_info.get("tag_name") or "")
            if tag_name:
                _, notes = _api_json(
                    "POST",
                    f"https://api.github.com/repos/{repo}/releases/generate-notes",
                    {"tag_name": tag_name},
                )
                if isinstance(notes, dict) and notes.get("body"):
                    patch_payload["body"] = notes["body"]
        _, updated = _api_json(
            "PATCH",
            f"https://api.github.com/repos/{repo}/releases/{rid}",
            patch_payload,
        )
        print(f"Published release: {updated.get('html_url') if isinstance(updated, dict) else rid}")
    else:
        print(f"Left release {rid} as draft.")
    return 0


def cmd_zip_dir(args: argparse.Namespace) -> int:
    src = pathlib.Path(args.src).resolve()
    out = pathlib.Path(args.out).resolve()
    out.parent.mkdir(parents=True, exist_ok=True)
    with zipfile.ZipFile(out, "w", compression=zipfile.ZIP_DEFLATED, compresslevel=9) as zf:
        for p in sorted(src.rglob("*")):
            if p.is_file():
                zf.write(p, p.relative_to(src).as_posix())
    print(f"Zipped {src} -> {out} ({out.stat().st_size} B)")
    return 0


def main() -> int:
    ap = argparse.ArgumentParser(description="GitHub Release asset staging helper")
    sub = ap.add_subparsers(dest="cmd", required=True)

    p_ed = sub.add_parser("ensure-draft")
    p_ed.add_argument("--tag", required=True)
    p_ed.add_argument("--title", default="")
    p_ed.add_argument("--commit", default="")
    p_ed.set_defaults(func=cmd_ensure_draft)

    p_up = sub.add_parser("upload")
    p_up.add_argument("--release-id", required=True)
    p_up.add_argument("--file", required=True)
    p_up.add_argument("--name", default="")
    p_up.set_defaults(func=cmd_upload)

    p_dl = sub.add_parser("download")
    p_dl.add_argument("--release-id", required=True)
    p_dl.add_argument("--name", required=True)
    p_dl.add_argument("--out", required=True)
    p_dl.add_argument("--gunzip", action="store_true")
    p_dl.set_defaults(func=cmd_download)

    p_fin = sub.add_parser("finalize")
    p_fin.add_argument("--release-id", required=True)
    p_fin.add_argument("--delete-asset", action="append", default=[])
    p_fin.add_argument("--publish", action="store_true")
    p_fin.set_defaults(func=cmd_finalize)

    p_zip = sub.add_parser("zip-dir")
    p_zip.add_argument("--src", required=True)
    p_zip.add_argument("--out", required=True)
    p_zip.set_defaults(func=cmd_zip_dir)

    args = ap.parse_args()
    return args.func(args)


if __name__ == "__main__":
    raise SystemExit(main())
