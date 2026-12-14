#!/usr/bin/env python3
"""Packages extracted `build-assets/` into hot-updatable release bundles + `manifest.json`.

Outputs (under `--out`, default `dist-assets/`, gitignored):
  - `aalc_assets_lite.zip`   (~3.2 MB): `assets/**` (anchors, sprites, theme packs, rules.json),
                                        `ui/**` (12 Sinner portraits), `meta.json`
  - `aalc_bundle_full.zip`   (~24 MB):  everything in lite + `models/**` (best.onnx + RapidOCR)
  - `manifest.json`:                    machine-readable update manifest consumed by the Android app

No extra sub-repository is needed: `.github/workflows/sync-upstream-assets.yml` publishes these
3 files directly to a rolling GitHub Release tag (`assets-latest`) on this repository.
"""

from __future__ import annotations

import argparse
import hashlib
import json
import sys
import time
import zipfile
from pathlib import Path
from typing import Sequence

LITE_TOP_DIRS = ("assets", "ui")
FULL_TOP_DIRS = ("assets", "ui", "models")
ZIP_FIXED_DATE_TIME = (2025, 1, 1, 0, 0, 0)
MANIFEST_SCHEMA_VERSION = 1


def _sha256_file(path: Path) -> str:
    h = hashlib.sha256()
    with path.open("rb") as fh:
        while True:
            chunk = fh.read(1 << 16)
            if not chunk:
                break
            h.update(chunk)
    return h.hexdigest()


def _collect_files(src_dir: Path, top_dirs: tuple[str, ...]) -> list[tuple[str, Path]]:
    items: list[tuple[str, Path]] = []
    for path in src_dir.rglob("*"):
        if not path.is_file():
            continue
        rel = path.relative_to(src_dir).as_posix()
        if rel == "meta.json" or any(rel.startswith(f"{d}/") for d in top_dirs):
            items.append((rel, path))
    items.sort(key=lambda pair: pair[0])
    return items


def _write_deterministic_zip(dest: Path, items: list[tuple[str, Path]]) -> tuple[int, str, int]:
    dest.parent.mkdir(parents=True, exist_ok=True)
    with zipfile.ZipFile(dest, "w", compression=zipfile.ZIP_DEFLATED, compresslevel=6) as zf:
        for rel, src in items:
            info = zipfile.ZipInfo(filename=rel, date_time=ZIP_FIXED_DATE_TIME)
            info.compress_type = zipfile.ZIP_DEFLATED
            info.external_attr = 0o644 << 16
            zf.writestr(info, src.read_bytes())
    return dest.stat().st_size, _sha256_file(dest), len(items)


def _compute_models_sha256(src_dir: Path) -> str:
    models_dir = src_dir / "models"
    if not models_dir.is_dir():
        return ""
    h = hashlib.sha256()
    for path in sorted(p for p in models_dir.rglob("*") if p.is_file()):
        rel = path.relative_to(src_dir).as_posix()
        h.update(rel.encode("utf-8"))
        h.update(b"\0")
        h.update(_sha256_file(path).encode("ascii"))
        h.update(b"\n")
    return h.hexdigest()


def parse_args(argv: Sequence[str] | None = None) -> argparse.Namespace:
    ap = argparse.ArgumentParser(
        description="Build lite/full hot-update zips and manifest.json from build-assets/.",
        formatter_class=argparse.ArgumentDefaultsHelpFormatter,
    )
    ap.add_argument("--src", type=Path, default=Path("build-assets"), help="extracted assets directory")
    ap.add_argument("--out", type=Path, default=Path("dist-assets"), help="release bundle output directory")
    ap.add_argument(
        "--base-url",
        type=str,
        default="",
        help="optional base download URL prefix (e.g. https://github.com/OWNER/REPO/releases/download/assets-latest)",
    )
    ap.add_argument(
        "--upstream-repo",
        type=str,
        default="KIYI671/AhabAssistantLimbusCompany",
        help="upstream GitHub repository identifier recorded in manifest.json",
    )
    return ap.parse_args(argv)


def main(argv: Sequence[str] | None = None) -> int:
    args = parse_args(argv)
    src_dir = args.src.resolve()
    out_dir = args.out.resolve()

    if not src_dir.is_dir():
        sys.exit(f"source directory missing: {src_dir}")
    meta_path = src_dir / "meta.json"
    if not meta_path.is_file():
        sys.exit(f"meta.json missing in {src_dir}; run scripts/extract_aalc_assets.py first")

    meta = json.loads(meta_path.read_text(encoding="utf-8"))
    upstream_info = meta.get("upstream", {}) if isinstance(meta, dict) else {}
    rules_info = meta.get("rules", {}) if isinstance(meta, dict) else {}

    lite_items = _collect_files(src_dir, LITE_TOP_DIRS)
    full_items = _collect_files(src_dir, FULL_TOP_DIRS)
    if not lite_items:
        sys.exit(f"no lite assets found in {src_dir}")

    lite_name = "aalc_assets_lite.zip"
    full_name = "aalc_bundle_full.zip"
    lite_size, lite_sha, lite_count = _write_deterministic_zip(out_dir / lite_name, lite_items)
    full_size, full_sha, full_count = _write_deterministic_zip(out_dir / full_name, full_items)
    models_sha = _compute_models_sha256(src_dir)

    base_url = args.base_url.rstrip("/")

    def _url_for(filename: str) -> str:
        return f"{base_url}/{filename}" if base_url else filename

    manifest = {
        "schema_version": MANIFEST_SCHEMA_VERSION,
        "upstream_repo": args.upstream_repo,
        "upstream_commit": str(upstream_info.get("rev", "")),
        "upstream_subject": str(upstream_info.get("head_subject", "")),
        "upstream_version": str(rules_info.get("upstream_version", "")),
        "built_at_utc": time.strftime("%Y-%m-%dT%H:%M:%SZ", time.gmtime()),
        "models_sha256": models_sha,
        "counts": meta.get("counts", {}),
        "rules_summary": rules_info,
        "lite": {
            "filename": lite_name,
            "url": _url_for(lite_name),
            "sha256": lite_sha,
            "size": lite_size,
            "files": lite_count,
        },
        "full": {
            "filename": full_name,
            "url": _url_for(full_name),
            "sha256": full_sha,
            "size": full_size,
            "files": full_count,
        },
    }

    manifest_path = out_dir / "manifest.json"
    manifest_path.write_text(
        json.dumps(manifest, indent=2, ensure_ascii=False) + "\n",
        encoding="utf-8",
    )

    print(f"wrote {lite_name:<22} {lite_count:>4} files  {lite_size:>10,} bytes  sha256={lite_sha[:16]}...")
    print(f"wrote {full_name:<22} {full_count:>4} files  {full_size:>10,} bytes  sha256={full_sha[:16]}...")
    print(f"wrote manifest.json          models_sha256={models_sha[:16]}...  upstream={manifest['upstream_commit'][:12]}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
