#!/usr/bin/env python3
"""Non-destructive extractor for the upstream AALC game assets.

The upstream project (default path: ``C:\\\\Users\\\\16049\\\\AppData\\\\Local\\\\Temp\\\\aalc-upstream``)
ships its template images as **2560x1440 canvases**: each ``*_assets.png`` / ``*_bbox.png``
is a full-game-screenshot with the UI element painted at its real position and black
padding everywhere else.  At runtime the upstream matcher (``utils/image_utils.py``)
resizes that canvas by ``win_size / 1440`` and template-matches it against the
screenshot.  That carries ~3.7 MPix of black padding per template, which is useless
for a phone-side matcher.

This script converts the upstream assets into a **crop + anchor** form that a C++20
matcher can consume directly:

* every 2560x1440 canvas is reduced to the non-black bounding box of its content
  (``kind: "anchor"``) and gains a screen-space rectangle + tap point at the target
  resolution (720p by default), so the phone matcher only has to search a ~100x60 ROI;
* every bare sprite (anything that is not a 2560x1440 canvas) is treated as a plain
  template (``kind: "crop"``);
* both are converted to **grayscale PNG** (BT.601 luma, the same weights OpenCV's
  ``COLOR_RGB2GRAY`` uses) and downscaled with area averaging, matching the
  ``INTER_AREA`` behaviour upstream uses when ``win_size < 1440``.

The upstream checkout is opened strictly read-only: its ``git rev-parse HEAD`` is
recorded, ``git status --porcelain`` must be empty both *before* and *after* the run,
and nothing is ever written inside it.

Outputs (all under ``--out``, which is gitignored — the game templates are copyrighted
and the ONNX models are large binaries, so they must never be committed)::

    build-assets/
      meta.json                       run + provenance record
      assets/anchors.json             anchor/crop table for the C++ matcher
      assets/theme_pack_list.json     upstream theme-pack weights, key order preserved
      assets/sprites/<theme>/<locale>/<rel>.png
      ui/sinner/sinner_NN.png         12 Sinner portraits, canonical 1..12 (2x6 grid)
      models/best.onnx                copied verbatim from the upstream checkout
      models/ch_PP-OCRv4_det_infer.onnx   RapidOCR PP-OCRv4 mobile detector (~4.5 MB)
      models/ch_PP-OCRv4_rec_infer.onnx   RapidOCR PP-OCRv4 mobile recognizer (~10.8 MB)
      models/ppocr_keys_v1.txt            PP-OCR dictionary (6623 entries)

anchors.json schema (version 1)
-------------------------------
::

    {
      "schema_version": 1,
      "base_width": 1280,          // target screen width  (16:9, --height*16/9)
      "base_height": 720,          // target screen height
      "upstream_rev": "a742895...",
      "anchors": [
        {
          "id":          "home/drive_assets",                       // rel path w/o .png
          "locale":      "share",                                   // en | zh_cn | share
          "theme":       "default",                                 // default | dark
          "kind":        "anchor",                                  // anchor | crop
          "sprite":      "sprites/default/share/home/drive_assets.png",
          "roi":         [954, 616, 55, 32],   // x,y,w,h at base_width/base_height
          "tap":         [981, 632],           // roi centre (x + w//2, y + h//2)
          "sprite_size": [55, 32],             // == roi w,h for anchors
          "threshold":   0.8
        }
      ]
    }

* ``kind == "anchor"`` entries carry ``roi`` + ``tap``; the sprite's content is known
  to sit inside that rectangle on a ``base_width x base_height`` frame.
* ``kind == "crop"`` entries are free-floating templates (no known screen position),
  so they omit ``roi``/``tap`` and are matched anywhere (upstream ``model="aggressive"``).
* ``id`` is the upstream-relative path without ``.png``; it is **not** globally unique,
  a path can exist both as ``theme=default`` and ``theme=dark``.  The unique key is the
  triple ``(id, locale, theme)``.  Entries are emitted sorted by
  ``(theme, locale, id)`` so diffs between runs are stable.

CLI
---
::

    python scripts/extract_aalc_assets.py \
        --upstream C:/Users/16049/AppData/Local/Temp/aalc-upstream \
        --height 720 --out build-assets

Add ``--skip-ocr-models`` to only copy ``best.onnx`` (no network access needed),
``--allow-dirty`` to tolerate a dirty upstream checkout (useful while iterating).
"""

from __future__ import annotations

import argparse
import ast
import json
import os
import re
import shutil
import subprocess
import sys
import time
import urllib.error
import urllib.request
from dataclasses import dataclass, field
from pathlib import Path
from typing import Any, Sequence

try:
    import numpy as np
except ImportError:  # pragma: no cover - numpy ships with most Pillow installs
    sys.exit("numpy is required: python -m pip install numpy")
try:
    from PIL import Image, ImageOps
except ImportError:  # pragma: no cover
    sys.exit("Pillow is required: python -m pip install pillow")


# --------------------------------------------------------------------------------------
# Upstream constants (verified against upstream rev a742895c42d26e28c3a4a306cc19b989fb4d0b4c)
# --------------------------------------------------------------------------------------
CANVAS_SIZE = (2560, 1440)          # every anchor source is a full 16:9 game screenshot
CANVAS_BASE_HEIGHT = 1440           # upstream scales templates by win_size / 1440
CANVAS_BASE_WIDTH = 2560
DEFAULT_TARGET_HEIGHT = 720
DEFAULT_THRESHOLD = 0.8             # upstream `Automation.find_element(threshold=0.8)`
# Per-anchor threshold overrides, keyed by upstream-relative id (without `.png`).
# These MUST live here rather than in `anchors.json`: the sync workflow
# (`.github/workflows/sync-upstream-assets.yml`) regenerates that file every
# 6 hours, which would silently drop a hand-edited threshold. Every
# (id, locale, theme) variant inherits its id's override.
THRESHOLD_OVERRIDES: dict[str, float] = {
    # upstream `tasks/base/retry.py:231/239`: click_element("base/retry.png", threshold=0.9)
    "base/retry": 0.90,
    # upstream `tasks/daily/luxcavation.py:18` (threshold=0.85)
    "luxcavation/thread_continuous_combat_show_box": 0.85,
    # upstream `tasks/daily/luxcavation.py:30` (threshold=0.85)
    "luxcavation/continuous_combat_up_box": 0.85,
}
KNOWN_THEMES = ("default", "dark")
KNOWN_LOCALES = ("share", "zh_cn", "en")
SPRITE_SUBDIR = "sprites"
ANCHORS_SCHEMA_VERSION = 1

# --------------------------------------------------------------------------------------
# Sinner selector portraits (AALC team_setting_card.py, 2 x 6 grid)
# --------------------------------------------------------------------------------------
# ``app/base_combination.py::SinnerSelect`` paints its card with
#     border-image: url(./assets/app/sinner/<config_name>/Sinner.png)
# i.e. the *full-body* ``Sinner.png`` and NOT the ``*_ID_Photo_3.png`` badge, so that is
# the file we mirror here.  Every upstream ``Sinner.png`` is 332x512 RGBA (Meursault is
# RGB), which is exactly the aspect ratio of AALC's 16px-rounded card.
SINNER_PORTRAITS: tuple[str, ...] = (
    "YiSang",
    "Faust",
    "DonQuixote",
    "Ryoshu",
    "Meursault",
    "HongLu",
    "Heathcliff",
    "Ishmael",
    "Rodion",
    "Sinclair",
    "Outis",
    "Gregor",
)
SINNER_PORTRAIT_FILE = "Sinner.png"
SINNER_PORTRAIT_MAX_PX = 192          # longest side, aspect ratio preserved
SINNER_PORTRAIT_SUBDIR = "ui/sinner"
# Every upstream portrait is card art that is opaque in practice, so the alpha plane is
# dropped and the sprite is emitted as a plain RGB PNG.  (Rodion carries a faint vignette
# whose alpha ranges 242..255, i.e. <= 5% translucency, which is visually identical to
# opaque.)  A 332x512 source downscaled to 124x192 costs ~45 KB at 8 bits per channel;
# snapping each channel to 5 bits (32 levels, ~36 dB PSNR, visually identical for this
# flat-shaded anime art) keeps every portrait at ~21-29 KB, i.e. crisp 192 px *and*
# phone-cheap.  Art with real transparency (alpha below SINNER_PORTRAIT_ALPHA_CUTOFF) is
# exported as full-depth RGBA instead and called out in the per-file record.
SINNER_PORTRAIT_RGB_BITS = 5
SINNER_PORTRAIT_ALPHA_CUTOFF = 224     # alpha >= this counts as opaque

# BT.601 luma weights, identical to OpenCV's COLOR_RGB2GRAY.
_LUMA = np.array([0.299, 0.587, 0.114], dtype=np.float32)

# RapidOCR PP-OCRv4 mobile models, from the SWHL/RapidOCR Hugging Face mirror.
OCR_MODELS: dict[str, dict[str, Any]] = {
    "ch_PP-OCRv4_det_infer.onnx": {
        "expected_size": 4_745_517,
        "urls": [
            "https://huggingface.co/SWHL/RapidOCR/resolve/main/PP-OCRv4/ch_PP-OCRv4_det_infer.onnx",
            "https://hf-mirror.com/SWHL/RapidOCR/resolve/main/PP-OCRv4/ch_PP-OCRv4_det_infer.onnx",
        ],
    },
    "ch_PP-OCRv4_rec_infer.onnx": {
        "expected_size": 10_857_958,
        "urls": [
            "https://huggingface.co/SWHL/RapidOCR/resolve/main/PP-OCRv4/ch_PP-OCRv4_rec_infer.onnx",
            "https://hf-mirror.com/SWHL/RapidOCR/resolve/main/PP-OCRv4/ch_PP-OCRv4_rec_infer.onnx",
        ],
    },
    "ppocr_keys_v1.txt": {
        "expected_size": 26_250,
        "urls": [
            "https://raw.githubusercontent.com/PaddlePaddle/PaddleOCR/main/ppocr/utils/ppocr_keys_v1.txt",
        ],
    },
}


# --------------------------------------------------------------------------------------
# Small helpers
# --------------------------------------------------------------------------------------
def log(msg: str) -> None:
    print(msg, flush=True)


# The upstream HEAD subject contains emoji; force UTF-8 (with replacement) so a GBK
# Windows console cannot crash the run.
for _stream in (sys.stdout, sys.stderr):
    try:
        _stream.reconfigure(encoding="utf-8", errors="replace")  # type: ignore[union-attr]
    except (AttributeError, ValueError):  # pragma: no cover - non-reconfigurable stream
        pass


def _warn(msg: str) -> None:
    print(f"warning: {msg}", file=sys.stderr, flush=True)


def _run_git(repo: Path, *args: str) -> str:
    """Run a read-only git command inside *repo* and return stdout."""
    proc = subprocess.run(
        ["git", "-C", str(repo), *args],
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        text=True,
        encoding="utf-8",
        errors="replace",
        check=False,
    )
    if proc.returncode != 0:
        raise RuntimeError(f"git {' '.join(args)} failed ({proc.returncode}): {proc.stderr.strip()}")
    return proc.stdout


@dataclass
class UpstreamState:
    rev: str
    subject: str
    dirty: list[str]

    @property
    def clean(self) -> bool:
        return not self.dirty


def upstream_state(repo: Path) -> UpstreamState:
    rev = _run_git(repo, "rev-parse", "HEAD").strip()
    subject = _run_git(repo, "log", "-1", "--pretty=%s").strip()
    porcelain = _run_git(repo, "status", "--porcelain")
    dirty = [line for line in porcelain.splitlines() if line.strip()]
    return UpstreamState(rev=rev, subject=subject, dirty=dirty)


def luma(rgb: np.ndarray) -> np.ndarray:
    """BT.601 luma of an HxWx3 uint8 array (matches cv2.COLOR_RGB2GRAY)."""
    out = rgb.astype(np.float32) @ _LUMA
    return np.clip(np.rint(out), 0, 255).astype(np.uint8)


def to_rgb_and_alpha(image: Image.Image) -> tuple[np.ndarray, np.ndarray | None]:
    """Normalise any Pillow image to (H,W,3) uint8 RGB + optional alpha plane."""
    if image.mode in ("P", "PA"):  # palette PNGs -> RGBA
        image = image.convert("RGBA")
    if image.mode == "LA":
        image = image.convert("RGBA")
    if image.mode == "L":
        return np.repeat(np.asarray(image, dtype=np.uint8)[:, :, None], 3, axis=2), None
    if image.mode == "I" or image.mode == "F":
        image = image.convert("L")
        return np.repeat(np.asarray(image, dtype=np.uint8)[:, :, None], 3, axis=2), None
    if image.mode == "RGBA":
        arr = np.asarray(image, dtype=np.uint8)
        return np.ascontiguousarray(arr[:, :, :3]), np.ascontiguousarray(arr[:, :, 3])
    image = image.convert("RGB")
    return np.asarray(image, dtype=np.uint8), None


def content_bbox(rgb: np.ndarray, alpha: np.ndarray | None) -> tuple[int, int, int, int] | None:
    """(x1, y1, x2, y2) of the non-black content, upstream `ImageUtils.get_bbox` style.

    Upstream thresholds on ``np.max(image[:, :, :3], axis=2) > 0``; we do the same on
    the RGB channels.  If the RGB planes are completely black but the alpha plane is
    not (a pure alpha mask), the alpha plane defines the content instead.
    """
    bright = rgb.max(axis=2) > 0
    if not bright.any():
        if alpha is None or not (alpha > 0).any():
            return None
        bright = alpha > 0
    xs = np.flatnonzero(bright.any(axis=0))
    ys = np.flatnonzero(bright.any(axis=1))
    return int(xs[0]), int(ys[0]), int(xs[-1]) + 1, int(ys[-1]) + 1


def resize_plane(plane: np.ndarray, size: tuple[int, int], upscale: bool) -> Image.Image:
    """Area-average downscale (PIL BOX ~= cv2.INTER_AREA); bilinear when upscaling."""
    img = Image.fromarray(plane, mode="L")
    if size == img.size:
        return img
    resample = Image.Resampling.BILINEAR if upscale else Image.Resampling.BOX
    return img.resize(size, resample)


def save_gray(img: Image.Image, path: Path) -> None:
    path.parent.mkdir(parents=True, exist_ok=True)
    img.save(path, format="PNG", optimize=True)


def write_json(path: Path, payload: Any, *, compact_lists: bool = True) -> None:
    """Stable, C++20-friendly JSON: 2-space indent, no NaN, no trailing commas."""
    text = json.dumps(payload, indent=2, ensure_ascii=False, allow_nan=False)
    if compact_lists:
        # Keep [x, y, w, h] / [w, h] on one line so the file stays greppable.
        text = re.sub(r"\[\s*([^\[\]{}]*?)\s*\]", lambda m: "[" + re.sub(r"\s*,\s*", ", ", m.group(1)) + "]", text)
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(text + "\n", encoding="utf-8")


# --------------------------------------------------------------------------------------
# Extraction
# --------------------------------------------------------------------------------------
@dataclass
class RunStats:
    anchors: int = 0
    crops: int = 0
    sprites: int = 0
    skipped: list[str] = field(default_factory=list)
    images_dir: Path | None = None


def classify(path: Path, size: tuple[int, int]) -> str:
    if size == CANVAS_SIZE:
        return "anchor"
    return "crop"


def extract_assets(
    upstream: Path,
    out_dir: Path,
    target_height: int,
    threshold: float,
) -> tuple[list[dict[str, Any]], RunStats, dict[str, Any]]:
    images_dir = upstream / "assets" / "images"
    if not images_dir.is_dir():
        raise SystemExit(f"upstream images directory not found: {images_dir}")

    target_width = int(round(target_height * CANVAS_BASE_WIDTH / CANVAS_BASE_HEIGHT))
    scale = target_height / float(CANVAS_BASE_HEIGHT)
    upscale = scale > 1.0

    sprites_root = out_dir / "assets" / SPRITE_SUBDIR
    if sprites_root.exists():
        shutil.rmtree(sprites_root)  # avoid stale sprites from an earlier run
    sprites_root.mkdir(parents=True, exist_ok=True)

    stats = RunStats(images_dir=images_dir)
    anchors: list[dict[str, Any]] = []
    theme_meta: dict[str, Any] = {}

    # assets/images/<theme>/<locale>/<rel...>.png  — sorted walk for deterministic output
    for theme_dir in sorted(p for p in images_dir.iterdir() if p.is_dir()):
        theme = theme_dir.name
        if theme not in KNOWN_THEMES:
            _warn(f"unknown theme directory '{theme}' (known: {', '.join(KNOWN_THEMES)}), including it anyway")
        theme_meta.setdefault(theme, {"locales": {}, "anchors": 0, "crops": 0})
        for locale_dir in sorted(p for p in theme_dir.iterdir() if p.is_dir()):
            locale = locale_dir.name
            if locale not in KNOWN_LOCALES:
                _warn(f"unknown locale directory '{theme}/{locale}' (known: {', '.join(KNOWN_LOCALES)}), including it anyway")
            theme_meta[theme]["locales"].setdefault(locale, {"anchors": 0, "crops": 0})

            for png in sorted(locale_dir.rglob("*.png")):
                rel = png.relative_to(locale_dir).as_posix()
                asset_id = rel[: -len(".png")]
                try:
                    with Image.open(png) as im:
                        im.load()
                        src_size = im.size
                        rgb, alpha = to_rgb_and_alpha(im)
                except Exception as exc:  # pragma: no cover - corrupt file guard
                    _warn(f"cannot read {png}: {exc}")
                    stats.skipped.append(f"{theme}/{locale}/{rel}: unreadable ({exc})")
                    continue

                kind = classify(png, src_size)
                bbox = content_bbox(rgb, alpha)
                if bbox is None:
                    _warn(f"{png.relative_to(upstream).as_posix()} is entirely black, skipping")
                    stats.skipped.append(f"{theme}/{locale}/{rel}: empty (all black)")
                    continue
                x1, y1, x2, y2 = bbox

                # Grayscale the *content only* (upstream templates are matched as gray).
                gray = luma(rgb[y1:y2, x1:x2])

                if kind == "anchor":
                    # Scale the 1440-base content box into target resolution.  Right/bottom
                    # edges are scaled then subtracted so the sprite width and roi width
                    # can never disagree by a rounding pixel.
                    x1t = int(round(x1 * scale))
                    y1t = int(round(y1 * scale))
                    x2t = max(x1t + 1, int(round(x2 * scale)))
                    y2t = max(y1t + 1, int(round(y2 * scale)))
                    x1t = max(0, min(x1t, target_width - 1))
                    y1t = max(0, min(y1t, target_height - 1))
                    x2t = min(target_width, x2t)
                    y2t = min(target_height, y2t)
                    w = x2t - x1t
                    h = y2t - y1t
                    sprite_img = resize_plane(gray, (w, h), upscale)
                    entry_tail = {
                        "roi": [x1t, y1t, w, h],
                        "tap": [x1t + w // 2, y1t + h // 2],
                    }
                    theme_meta[theme]["anchors"] += 1
                    theme_meta[theme]["locales"][locale]["anchors"] += 1
                    stats.anchors += 1
                else:
                    # Bare crop: trim its own black padding, then scale.
                    w = max(1, int(round((x2 - x1) * scale)))
                    h = max(1, int(round((y2 - y1) * scale)))
                    sprite_img = resize_plane(gray, (w, h), upscale)
                    entry_tail = {}
                    theme_meta[theme]["crops"] += 1
                    theme_meta[theme]["locales"][locale]["crops"] += 1
                    stats.crops += 1

                sprite_rel = f"{SPRITE_SUBDIR}/{theme}/{locale}/{rel}"
                save_gray(sprite_img, out_dir / "assets" / sprite_rel)
                stats.sprites += 1

                entry: dict[str, Any] = {
                    "id": asset_id,
                    "locale": locale,
                    "theme": theme,
                    "kind": kind,
                    "sprite": sprite_rel,
                    **entry_tail,
                    "sprite_size": [w, h],
                    "threshold": THRESHOLD_OVERRIDES.get(asset_id, threshold),
                }
                anchors.append(entry)

    # keep field order stable: roi/tap come before sprite_size for anchors (as documented)
    anchors.sort(key=lambda e: (e["theme"], e["locale"], e["id"]))
    meta = {
        "target_width": target_width,
        "target_height": target_height,
        "scale": scale,
        "themes": theme_meta,
    }
    return anchors, stats, meta


# --------------------------------------------------------------------------------------
# Sinner selector portraits
# --------------------------------------------------------------------------------------
def extract_sinner_portraits(
    upstream: Path,
    out_dir: Path,
    max_px: int = SINNER_PORTRAIT_MAX_PX,
    rgb_bits: int = SINNER_PORTRAIT_RGB_BITS,
) -> dict[str, Any]:
    """Mirror the 12 ``Sinner.png`` selector portraits as ``ui/sinner/sinner_NN.png``.

    Names are emitted in AALC's canonical 1..12 order (row 0 = 1..6, row 1 = 7..12 of the
    2 x 6 ``QGridLayout`` in ``app/team_setting_card.py``).  Each portrait is Lanczos-
    downscaled so its longest side is ``max_px`` (aspect ratio preserved, so the 332x512
    sources become 124x192), then written as an opaque RGB PNG with ``rgb_bits`` bits per
    channel.  Opaque card art loses nothing by dropping the alpha plane; a source that
    does carry transparency is kept as full-depth RGBA instead.
    """
    src_root = upstream / "assets" / "app" / "sinner"
    if not src_root.is_dir():
        raise SystemExit(f"upstream sinner directory not found: {src_root}")

    dest_root = out_dir / SINNER_PORTRAIT_SUBDIR
    if dest_root.exists():
        shutil.rmtree(dest_root)  # avoid stale portraits from an earlier run
    dest_root.mkdir(parents=True, exist_ok=True)

    portraits: list[dict[str, Any]] = []
    for index, name in enumerate(SINNER_PORTRAITS, start=1):
        src = src_root / name / SINNER_PORTRAIT_FILE
        if not src.is_file():
            raise SystemExit(f"missing sinner portrait: {src}")
        with Image.open(src) as im:
            im.load()
            src_size = im.size
            img = im.convert("RGBA")
        alpha = np.asarray(img)[:, :, 3]
        transparent = bool((alpha < SINNER_PORTRAIT_ALPHA_CUTOFF).any())
        alpha_min = int(alpha.min())

        # Longest side -> max_px, other side follows the source aspect ratio.
        scale = max_px / float(max(src_size))
        size = (
            max(1, int(round(src_size[0] * scale))),
            max(1, int(round(src_size[1] * scale))),
        )
        if size != src_size:
            img = img.resize(size, Image.Resampling.LANCZOS)

        if transparent:
            # Genuine alpha: keep RGBA (no posterisation) so edges stay soft.
            out_img = img
            mode = "RGBA"
            depth = 8
        else:
            out_img = img.convert("RGB")
            if rgb_bits < 8:
                out_img = ImageOps.posterize(out_img, rgb_bits)
            mode = "RGB"
            depth = rgb_bits

        out_name = f"sinner_{index:02d}.png"
        out_path = dest_root / out_name
        out_img.save(out_path, format="PNG", optimize=True)

        portraits.append({
            "index": index,
            "sinner": name,
            "sprite": f"{SINNER_PORTRAIT_SUBDIR}/{out_name}",
            "source": f"assets/app/sinner/{name}/{SINNER_PORTRAIT_FILE}",
            "source_size": [src_size[0], src_size[1]],
            "source_alpha": "rgba" if transparent else "opaque",
            "source_alpha_min": alpha_min,
            "size": [size[0], size[1]],
            "mode": mode,
            "bits_per_channel": depth,
            "bytes": out_path.stat().st_size,
        })

    write_json(out_dir / SINNER_PORTRAIT_SUBDIR / "portraits.json", {
        "schema_version": 1,
        "grid": [2, 6],
        "order": "row-major, AALC team_setting_card.py QGridLayout",
        "source_file": SINNER_PORTRAIT_FILE,
        "max_px": max_px,
        "rgb_bits": rgb_bits,
        "portraits": portraits,
    })
    return {
        "dir": SINNER_PORTRAIT_SUBDIR,
        "count": len(portraits),
        "max_px": max_px,
        "rgb_bits": rgb_bits,
        "total_bytes": sum(p["bytes"] for p in portraits),
        "portraits": portraits,
    }


# --------------------------------------------------------------------------------------
# theme_pack_list extraction (YAML -> JSON, key order preserved)
# --------------------------------------------------------------------------------------
_YAML_TOP_KEY = re.compile(r"^(?P<key>\S.*?):\s*(?P<value>\S.*)?$")


def _parse_simple_yaml(text: str) -> dict[str, Any]:
    """Fallback parser for the flat upstream theme-pack file (no PyYAML installed)."""
    result: dict[str, Any] = {}
    current: str | None = None
    for raw in text.splitlines():
        line = raw.split("#", 1)[0].rstrip()
        if not line.strip():
            continue
        if not raw.startswith(" "):
            m = _YAML_TOP_KEY.match(line)
            if not m:
                continue
            key, value = m.group("key").strip(), (m.group("value") or "").strip()
            if value:
                result[key] = int(value)
                current = None
            else:
                result[key] = {}
                current = key
        else:
            if current is None:
                continue
            m = _YAML_TOP_KEY.match(line.strip())
            if not m:
                continue
            key, value = m.group("key").strip(), (m.group("value") or "").strip()
            result[current][key] = int(value) if value else None
    return result


def load_yaml(text: str) -> dict[str, Any]:
    try:
        import yaml  # type: ignore
    except ImportError:
        return _parse_simple_yaml(text)
    loaded = yaml.safe_load(text)
    if not isinstance(loaded, dict):
        raise SystemExit("theme_pack_list.example.yaml did not parse to a mapping")
    return loaded


def extract_theme_pack_list(upstream: Path, out_dir: Path) -> dict[str, Any]:
    src = upstream / "assets" / "config" / "theme_pack_list.example.yaml"
    if not src.is_file():
        raise SystemExit(f"theme pack list not found: {src}")
    parsed = load_yaml(src.read_text(encoding="utf-8"))
    # json.dumps preserves dict insertion order == exact YAML key order.
    write_json(out_dir / "assets" / "theme_pack_list.json", parsed)
    summary = {
        "path": "assets/theme_pack_list.json",
        "top_level_keys": list(parsed.keys()),
        "list_lengths": {
            k: len(v) for k, v in parsed.items() if isinstance(v, (dict, list))
        },
        "preferred_thresholds": parsed.get("preferred_thresholds"),
    }
    return summary


# --------------------------------------------------------------------------------------
# Data-driven gameplay rules extraction (Layer 2 hot-updatable rules.json)
# --------------------------------------------------------------------------------------
def _ast_extract_assign(py_file: Path, name: str, default: Any) -> Any:
    """Safely parse a module- or class-level literal assignment from upstream Python."""
    if not py_file.is_file():
        return default
    try:
        tree = ast.parse(py_file.read_text(encoding="utf-8"))
    except (OSError, SyntaxError):
        return default
    for node in ast.walk(tree):
        if isinstance(node, ast.Assign):
            for target in node.targets:
                if isinstance(target, ast.Name) and target.id == name:
                    try:
                        return ast.literal_eval(node.value)
                    except (ValueError, SyntaxError):
                        return default
    return default


def _collect_shop_ids(upstream: Path, subdir: str) -> list[str]:
    base = upstream / "assets" / "images" / "default" / "share" / subdir
    if not base.is_dir():
        return []
    out: list[str] = []
    for p in sorted(base.iterdir()):
        if p.is_file() and p.suffix.lower() == ".png":
            out.append(f"{subdir}/{p.stem}")
    return out


def extract_rules(upstream: Path, out_dir: Path, upstream_rev: str) -> dict[str, Any]:
    """Extract hot-updatable data-driven Mirror Dungeon / Event / Shop rules."""
    version_file = upstream / "assets" / "config" / "version.txt"
    upstream_version = version_file.read_text(encoding="utf-8").strip() if version_file.is_file() else ""

    must_purchase = _collect_shop_ids(upstream, "mirror/shop/must_purchase")
    must_be_abandoned = _collect_shop_ids(upstream, "mirror/shop/must_be_abandoned")
    fusion_result = _collect_shop_ids(upstream, "mirror/shop/fusion_result")

    reward_py = upstream / "tasks" / "mirror" / "reward_card.py"
    raw_reward = _ast_extract_assign(
        reward_py,
        "reward_card_model",
        {
            0: ["gain_starlight", "gain_ego", "gain_cost", "gain_cost_and_ego", "gain_ego_resource"],
            1: ["gain_starlight", "gain_cost", "gain_ego", "gain_cost_and_ego", "gain_ego_resource"],
            2: ["gain_cost", "gain_ego", "gain_cost_and_ego", "gain_ego_resource", "gain_starlight"],
            3: ["gain_ego", "gain_cost", "gain_cost_and_ego", "gain_ego_resource", "gain_starlight"],
        },
    )
    reward_priority = {str(k): list(v) for k, v in raw_reward.items()}

    event_py = upstream / "tasks" / "event" / "event_handling.py"
    success_assets = [
        str(s).removesuffix(".png")
        for s in _ast_extract_assign(
            event_py, "SUCCESS_LEVEL_ASSETS", ("event/very_high.png", "event/high.png", "event/normal.png")
        )
    ]
    warn_assets = [
        str(s).removesuffix(".png")
        for s in _ast_extract_assign(
            event_py, "WARN_LEVEL_ASSETS", ("event/low.png", "event/very_low.png")
        )
    ]
    success_priority = list(
        _ast_extract_assign(
            event_py, "SUCCESS_LEVEL_PRIORITY", ("very high", "high", "normal", "low", "very low")
        )
    )
    success_threshold = float(_ast_extract_assign(event_py, "SUCCESS_LEVEL_THRESHOLD", 0.74))

    rules_payload: dict[str, Any] = {
        "schema_version": 1,
        "upstream_rev": upstream_rev,
        "upstream_version": upstream_version,
        "shop": {
            "must_purchase": must_purchase,
            "must_be_abandoned": must_be_abandoned,
            "fusion_result": fusion_result,
        },
        "reward_card_priority": reward_priority,
        "event": {
            "success_level_assets": success_assets,
            "warn_level_assets": warn_assets,
            "success_level_priority": success_priority,
            "success_level_threshold": success_threshold,
        },
    }
    write_json(out_dir / "assets" / "rules.json", rules_payload)
    return {
        "path": "assets/rules.json",
        "upstream_version": upstream_version,
        "must_purchase": len(must_purchase),
        "must_be_abandoned": len(must_be_abandoned),
        "fusion_result": len(fusion_result),
        "reward_modes": len(reward_priority),
    }


# --------------------------------------------------------------------------------------
# Models
# --------------------------------------------------------------------------------------
_ONNX_MAGIC = b"\x08"  # protobuf field 1 (ir_version) as the first byte of every ONNX model


def looks_like_onnx(path: Path) -> tuple[bool, str]:
    with path.open("rb") as fh:
        head = fh.read(64)
    if not head:
        return False, "empty file"
    if head.lstrip()[:1] == b"<":
        return False, "HTML/text payload (bad URL, not an ONNX binary)"
    if head[:1] != _ONNX_MAGIC:
        return False, f"unexpected first byte 0x{head[0]:02x} (expected 0x08 protobuf field)"
    return True, "ok"


def looks_like_ppocr_dict(path: Path) -> tuple[bool, str]:
    text = path.read_text(encoding="utf-8")
    lines = text.splitlines()
    if len(lines) < 6000:
        return False, f"only {len(lines)} entries (expected ~6623)"
    return True, f"{len(lines)} entries"


def _download(url: str, dest: Path, expected_size: int) -> None:
    """Stream *url* to a ``.part`` file, then atomically move it into *dest*."""
    req = urllib.request.Request(url, headers={"User-Agent": "aalc-extractor/1.0"})
    tmp_path = dest.with_name(dest.name + ".part")
    tmp_path.unlink(missing_ok=True)
    try:
        with urllib.request.urlopen(req, timeout=120) as resp, tmp_path.open("wb") as tmp:
            written = 0
            while True:
                chunk = resp.read(1 << 20)
                if not chunk:
                    break
                tmp.write(chunk)
                written += len(chunk)
                if written > expected_size * 1.5 + (1 << 20):
                    raise RuntimeError(f"download {url} exceeded expected size ({written} bytes)")
        os.replace(tmp_path, dest)
    except BaseException:
        tmp_path.unlink(missing_ok=True)
        raise


def fetch_models(models_dir: Path, *, include_ocr: bool, best_onnx_src: Path | None) -> dict[str, Any]:
    models_dir.mkdir(parents=True, exist_ok=True)
    record: dict[str, Any] = {}

    if best_onnx_src is not None:
        if not best_onnx_src.is_file():
            raise SystemExit(f"upstream best.onnx not found: {best_onnx_src}")
        dest = models_dir / "best.onnx"
        shutil.copyfile(best_onnx_src, dest)
        record["best.onnx"] = {"bytes": dest.stat().st_size, "source": f"upstream:{best_onnx_src.name}"}

    if not include_ocr:
        return record

    for name, spec in OCR_MODELS.items():
        dest = models_dir / name
        expected = int(spec["expected_size"])
        if dest.is_file() and dest.stat().st_size == expected:
            (ok, why) = looks_like_onnx(dest) if name.endswith(".onnx") else looks_like_ppocr_dict(dest)
            if ok:
                log(f"  {name}: already present ({dest.stat().st_size} bytes, {why})")
                record[name] = {"bytes": dest.stat().st_size, "source": "cache"}
                continue
            _warn(f"cached {name} rejected ({why}), re-downloading")

        last_error = ""
        for url in spec["urls"]:
            try:
                log(f"  downloading {name} <- {url}")
                _download(url, dest, expected)
                got = dest.stat().st_size
                if abs(got - expected) > max(1024, expected * 0.01):
                    _warn(f"{name}: size {got} != expected {expected}, retrying next mirror")
                    last_error = f"size mismatch {got} != {expected}"
                    dest.unlink(missing_ok=True)
                    continue
                check = (lambda p: looks_like_onnx(p)) if name.endswith(".onnx") else (
                    lambda p: looks_like_ppocr_dict(p))
                ok, why = check(dest)
                if not ok:
                    last_error = f"validation failed: {why}"
                    _warn(f"{name}: {last_error}")
                    dest.unlink(missing_ok=True)
                    continue
                log(f"  {name}: {got} bytes, {why}")
                record[name] = {"bytes": got, "source": url}
                break
            except (urllib.error.URLError, RuntimeError, OSError, ValueError) as exc:
                last_error = str(exc)
                _warn(f"{name}: {url} failed: {exc}")
        else:
            raise SystemExit(f"could not download {name}: {last_error}")
    return record


# --------------------------------------------------------------------------------------
# CLI
# --------------------------------------------------------------------------------------
def default_upstream() -> Path:
    return Path(os.environ.get("AALC_UPSTREAM_DIR", r"C:\Users\16049\AppData\Local\Temp\aalc-upstream"))


def parse_args(argv: Sequence[str] | None = None) -> argparse.Namespace:
    ap = argparse.ArgumentParser(
        description="Non-destructive extraction of upstream AALC templates into crop+anchor form.",
        formatter_class=argparse.ArgumentDefaultsHelpFormatter,
    )
    ap.add_argument("--upstream", type=Path, default=default_upstream(),
                    help="read-only upstream checkout (never modified)")
    ap.add_argument("--height", type=int, default=DEFAULT_TARGET_HEIGHT,
                    help="target screen height; 1440-base coordinates are scaled by height/1440")
    ap.add_argument("--out", type=Path, default=Path("build-assets"),
                    help="output directory (gitignored)")
    ap.add_argument("--threshold", type=float, default=DEFAULT_THRESHOLD,
                    help="default match threshold recorded per anchor")
    ap.add_argument("--models-dir", type=Path, default=None,
                    help="where to write models (default: <out>/models)")
    ap.add_argument("--skip-ocr-models", action="store_true",
                    help="do not download the RapidOCR PP-OCRv4 models (best.onnx is still copied)")
    ap.add_argument("--allow-dirty", action="store_true",
                    help="continue even if the upstream checkout has local modifications")
    return ap.parse_args(argv)


def main(argv: Sequence[str] | None = None) -> int:
    args = parse_args(argv)
    upstream: Path = args.upstream.resolve()
    out_dir: Path = args.out.resolve()
    models_dir = (args.models_dir or (out_dir / "models")).resolve()

    if not upstream.is_dir():
        sys.exit(f"upstream directory missing: {upstream}")
    height = int(args.height)
    if height < 240 or height > 4320:
        sys.exit(f"--height {height} out of range")
    if abs(height * 16 / 9 - round(height * 16 / 9)) > 0.5:
        _warn(f"height {height} is not exactly 16:9; width will be rounded")

    log(f"upstream : {upstream}")
    log(f"out      : {out_dir}")
    log(f"target   : {int(round(height * 16 / 9))}x{height} (scale {height / CANVAS_BASE_HEIGHT:.4f})")

    before = upstream_state(upstream)
    log(f"upstream rev: {before.rev}  ({before.subject})")
    log(f"upstream clean (before): {before.clean}")
    if not before.clean:
        for line in before.dirty[:20]:
            _warn(f"dirty: {line}")
        if not args.allow_dirty:
            sys.exit("upstream checkout is dirty; aborting (use --allow-dirty to override). "
                     "The extractor itself never writes there.")

    out_dir.mkdir(parents=True, exist_ok=True)

    log("\n[1/5] extracting templates -> anchors.json + grayscale sprites")
    started = time.time()
    anchors, stats, extraction_meta = extract_assets(upstream, out_dir, height, float(args.threshold))
    log(f"      anchors: {stats.anchors}  crops: {stats.crops}  sprites written: {stats.sprites}"
        f"  skipped: {len(stats.skipped)}  ({time.time() - started:.2f}s)")

    write_json(out_dir / "assets" / "anchors.json", {
        "schema_version": ANCHORS_SCHEMA_VERSION,
        "base_width": extraction_meta["target_width"],
        "base_height": extraction_meta["target_height"],
        "upstream_rev": before.rev,
        "anchors": anchors,
    })
    log(f"      wrote assets/anchors.json ({len(anchors)} entries)")

    log("\n[2/5] extracting theme pack weights")
    theme_pack = extract_theme_pack_list(upstream, out_dir)
    log(f"      top-level keys: {theme_pack['top_level_keys']}")
    log(f"      list lengths: {theme_pack['list_lengths']}, preferred_thresholds={theme_pack['preferred_thresholds']}")

    log("\n[3/6] extracting data-driven rules (rules.json)")
    rules_summary = extract_rules(upstream, out_dir, before.rev)
    log(
        f"      upstream_version={rules_summary['upstream_version'] or 'unknown'} "
        f"must_purchase={rules_summary['must_purchase']} "
        f"must_be_abandoned={rules_summary['must_be_abandoned']} "
        f"fusion_result={rules_summary['fusion_result']}"
    )

    log("\n[4/6] extracting sinner selector portraits")
    sinners = extract_sinner_portraits(upstream, out_dir)
    for portrait in sinners["portraits"]:
        log(f"      sinner_{portrait['index']:02d}.png <- {portrait['sinner']:<11} "
            f"{portrait['source_size'][0]}x{portrait['source_size'][1]} -> "
            f"{portrait['size'][0]}x{portrait['size'][1]}  {portrait['bytes']:>6} bytes")
    log(f"      {sinners['count']} portraits, {sinners['total_bytes']} bytes total")

    log("\n[5/6] models")
    models = fetch_models(
        models_dir,
        include_ocr=not args.skip_ocr_models,
        best_onnx_src=upstream / "assets" / "model" / "best.onnx",
    )
    for name, info in models.items():
        log(f"      {name}: {info['bytes']} bytes")

    log("\n[6/6] post-run upstream integrity check")
    after = upstream_state(upstream)
    log(f"upstream clean (after): {after.clean}  (rev unchanged: {after.rev == before.rev})")
    if not after.clean:
        for line in after.dirty[:20]:
            _warn(f"dirty after run: {line}")
        _warn("upstream checkout changed during extraction — investigate immediately")

    meta = {
        "schema_version": 1,
        "generator": "scripts/extract_aalc_assets.py",
        "generated_at": time.strftime("%Y-%m-%dT%H:%M:%SZ", time.gmtime()),
        "python": sys.version.split()[0],
        "pillow": Image.__version__,
        "numpy": np.__version__,
        "upstream": {
            "path": str(upstream),
            "rev": before.rev,
            "head_subject": before.subject,
            "clean_before": before.clean,
            "clean_after": after.clean,
            "rev_unchanged": after.rev == before.rev,
        },
        "source_canvas": {"width": CANVAS_BASE_WIDTH, "height": CANVAS_BASE_HEIGHT},
        "target": {
            "width": extraction_meta["target_width"],
            "height": extraction_meta["target_height"],
            "scale": extraction_meta["scale"],
            "threshold": float(args.threshold),
            "grayscale": "BT.601 luma (== cv2.COLOR_RGB2GRAY)",
            "downscale": "area average (PIL BOX ~= cv2.INTER_AREA)",
        },
        "counts": {
            "anchors": stats.anchors,
            "crops": stats.crops,
            "sprites": stats.sprites,
            "skipped": len(stats.skipped),
            "skipped_items": stats.skipped[:20],
        },
        "themes": extraction_meta["themes"],
        "sinner_portraits": sinners,
        "theme_pack_list": theme_pack,
        "rules": rules_summary,
        "models": models,
    }
    write_json(out_dir / "meta.json", meta)
    log(f"      wrote meta.json")

    log("\nsummary")
    log(f"  anchors.json entries : {len(anchors)} ({stats.anchors} anchors + {stats.crops} crops)")
    log(f"  sprites              : {stats.sprites}")
    log(f"  sinner portraits     : {sinners['count']} -> {out_dir / SINNER_PORTRAIT_SUBDIR}")
    log(f"  models               : {models_dir}")
    for name, info in models.items():
        log(f"    {name:<28} {info['bytes']:>10} bytes")
    if not after.clean:
        log("  !! upstream checkout is NOT clean after the run")
        return 2
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
