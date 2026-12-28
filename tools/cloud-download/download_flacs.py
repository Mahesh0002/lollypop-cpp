#!/usr/bin/env python3
"""
download_flacs.py — YouTube -> FLAC downloader + SHA-256 catalogue builder.

Downloads audio from YouTube (single video, search query, or playlist/album),
remuxes it to FLAC via ffmpeg, computes the SHA-256 of every file and writes a
read-only catalogue JSON. Designed to run in Colab / Kaggle / GitHub Actions:

    1. download FLACs here (this machine)
    2. hash each file -> content-addressed name `<sha256>.flac`
    3. write catalogue.json (the only thing you really need to keep)
    4. upload the FLACs to the HF Storage Bucket (aws s3 cp -> s3.hf.co)
    5. delete local FLACs; download catalogue.json back when finished

Only yt-dlp + ffmpeg are required. Metadata (title/artist/album/duration) is
read from yt-dlp's own JSON, so no extra tag library is needed.

Example (single track):
    python download_flacs.py --input "https://youtu.be/..." --output-dir ./flacs \
                             --catalogue-out ./catalogue.json

Example (album / playlist, everything):
    python download_flacs.py --input "https://youtube.com/playlist?list=..." \
                             --album --output-dir ./flacs --catalogue-out ./catalogue.json

Example (search text):
    python download_flacs.py --input "Artist - Song Title"

After the run, upload every `*.flac` to the HF bucket, e.g.:
    aws --profile hf-write --endpoint-url https://Lord731095.s3.hf.co \
        s3 cp ./flacs/ s3://lollypop-cloud/media/ --recursive --content-type audio/flac
"""

from __future__ import annotations

import argparse
import hashlib
import json
import os
import re
import shutil
import sys
import unicodedata
from datetime import datetime, timezone
from pathlib import Path
from typing import Any, Optional

try:
    import yt_dlp
except ImportError as exc:
    raise SystemExit(
        "yt-dlp is not installed. Run:  pip install yt-dlp\n"
        "You also need ffmpeg on PATH (apt-get install ffmpeg)."
    ) from exc


# --------------------------------------------------------------------------- #
# helpers
# --------------------------------------------------------------------------- #

def sha256_file(path: Path) -> str:
    h = hashlib.sha256()
    with path.open("rb") as f:
        for chunk in iter(lambda: f.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()


def slugify(text: str, max_len: int = 80) -> str:
    text = unicodedata.normalize("NFKD", text or "unknown")
    text = "".join(c for c in text if not unicodedata.combining(c))
    text = re.sub(r"[^\w\s-]", "", text).strip().lower()
    text = re.sub(r"[-\s]+", "-", text)
    return text[:max_len] or "unknown"


def iso_now() -> str:
    return datetime.now(timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ")


def looks_like_url(text: str) -> bool:
    return bool(re.match(r"^(https?://|youtube|youtu\.be|music\.youtube)", text, re.I))


def search_query(text: str) -> str:
    """If it isn't already a URL, turn it into a yt-dlp search request."""
    if looks_like_url(text):
        return text
    return "ytsearch1:" + text


# --------------------------------------------------------------------------- #
# yt-dlp wrapper
# --------------------------------------------------------------------------- #

def build_ydl_opts(staging_dir: Path, album: bool) -> dict[str, Any]:
    return {
        "format": "bestaudio/best",
        # Post-process: remux to FLAC (lossless), keep original removed.
        "postprocessors": [
            {
                "key": "FFmpegExtractAudio",
                "preferredcodec": "flac",
                "preferredquality": "0",  # 0 = best for lossless codecs
            }
        ],
        "outtmpl": str(staging_dir / "%(id)s.%(ext)s"),
        "noplaylist": not album,
        "ignoreerrors": True,
        "quiet": True,
        "no_warnings": True,
        "concurrent_fragment_downloads": 5,
        # Don't write thumbnails/subs — we only want the audio FLAC.
        "writethumbnail": False,
        "writesubtitles": False,
        "writeinfojson": False,
    }


def iter_entries(info: dict[str, Any]) -> list[dict[str, Any]]:
    """Return a list of downloadable entries from an extract_info result."""
    entries = info.get("entries") or []
    if entries:
        return [e for e in entries if e]
    return [info]


# --------------------------------------------------------------------------- #
# main download + catalogue
# --------------------------------------------------------------------------- #

def download_and_catalogue(
    user_input: str,
    *,
    album: bool,
    output_dir: Path,
    catalogue_out: Path,
    staging_dir: Path,
    max_downloads: Optional[int] = None,
) -> dict[str, Any]:
    output_dir.mkdir(parents=True, exist_ok=True)
    staging_dir.mkdir(parents=True, exist_ok=True)
    catalogue_out.parent.mkdir(parents=True, exist_ok=True)

    url = search_query(user_input)

    ydl_opts = build_ydl_opts(staging_dir, album)
    if max_downloads:
        ydl_opts["max_downloads"] = max_downloads

    tracks: list[dict[str, Any]] = []

    with yt_dlp.YoutubeDL(ydl_opts) as ydl:
        info = ydl.extract_info(url, download=True)

    for entry in iter_entries(info):
        if not entry:
            continue
        fname = entry.get("_filename") or entry.get("filepath")
        if not fname:
            continue
        src = Path(fname)
        if not src.exists():
            # yt-dlp sometimes reports the pre-convert path; the FLAC sits next to it.
            flac = src.with_suffix(".flac")
            if flac.exists():
                src = flac
            else:
                continue

        # SHA-256 of the final FLAC -> content-addressed filename (dedupes repeats).
        digest = sha256_file(src)
        dest = output_dir / f"{digest}.flac"

        if dest.exists():
            # Already have identical content; drop the staging copy.
            try:
                src.unlink()
            except OSError:
                pass
            size = dest.stat().st_size
        else:
            try:
                shutil.move(str(src), str(dest))
            except OSError:
                # Cross-device fallback: copy then remove.
                shutil.copy2(src, dest)
                try:
                    src.unlink()
                except OSError:
                    pass
            size = dest.stat().st_size

        tracks.append(
            {
                "sha256": digest,
                "file": dest.name,
                "size": size,
                "title": entry.get("title") or slugify(dest.stem),
                "artist": entry.get("artist") or entry.get("uploader") or "",
                "album": entry.get("album") or "",
                "duration_ms": int((entry.get("duration") or 0) * 1000),
                "source_url": entry.get("webpage_url") or entry.get("url") or url,
                "extractor": entry.get("extractor") or "",
            }
        )

    # Clean staging leftovers.
    for leftover in staging_dir.iterdir():
        try:
            leftover.unlink()
        except OSError:
            pass

    catalogue = {
        "format_version": 1,
        "generated_at": iso_now(),
        "source": user_input,
        "album": album,
        "count": len(tracks),
        "tracks": tracks,
    }

    tmp_cat = catalogue_out.with_suffix(catalogue_out.suffix + ".tmp")
    tmp_cat.write_text(json.dumps(catalogue, indent=2, ensure_ascii=False), encoding="utf-8")
    tmp_cat.replace(catalogue_out)

    return catalogue


# --------------------------------------------------------------------------- #
# CLI
# --------------------------------------------------------------------------- #

def main(argv: Optional[list[str]] = None) -> int:
    parser = argparse.ArgumentParser(
        description="Download YouTube audio as FLAC and build a SHA-256 catalogue."
    )
    parser.add_argument("--input", required=True, help="YouTube URL, playlist URL, or search text")
    parser.add_argument(
        "--album",
        action="store_true",
        help="Treat input as a playlist/album and download every entry",
    )
    parser.add_argument(
        "--output-dir",
        default="./flacs",
        help="Directory for content-addressed FLACs (<sha256>.flac)",
    )
    parser.add_argument(
        "--catalogue-out",
        default="./catalogue.json",
        help="Path to write the catalogue JSON",
    )
    parser.add_argument(
        "--staging-dir",
        default="./.staging",
        help="Temporary working directory (cleaned up automatically)",
    )
    parser.add_argument(
        "--max-downloads",
        type=int,
        default=None,
        help="Cap number of entries downloaded (album mode only)",
    )
    args = parser.parse_args(argv)

    # Fail fast if ffmpeg is missing — yt-dlp can't remux to FLAC without it.
    if not shutil.which("ffmpeg"):
        print("error: ffmpeg not found on PATH. Install it (e.g. apt-get install -y ffmpeg).",
              file=sys.stderr)
        return 2

    try:
        cat = download_and_catalogue(
            args.input,
            album=args.album,
            output_dir=Path(args.output_dir),
            catalogue_out=Path(args.catalogue_out),
            staging_dir=Path(args.staging_dir),
            max_downloads=args.max_downloads,
        )
    except Exception as exc:  # noqa: BLE001
        print(f"error: {exc}", file=sys.stderr)
        return 1

    print(f"downloaded+hashed {cat['count']} track(s)")
    print(f"FLACs: {args.output_dir}")
    print(f"catalogue: {args.catalogue_out}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
