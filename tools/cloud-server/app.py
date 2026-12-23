#!/usr/bin/env python3
"""
Lollypop Cloud Media Server
===========================

HTTP server that serves the Lollypop cloud music library from the Hugging Face
Storage Bucket (S3-compatible). Provides:

  GET /manifest          - current manifest JSON
  GET /catalogue/download - download catalogue SQLite
  GET /search?q=...      - LIKE search on title/artist/album
  GET /track/{sha256}    - track metadata
  GET /media/{sha256}.flac - proxy media file (streams from bucket)
  GET /health            - health check

Uploads (media + catalogue + manifest) are done separately by
`push_media_check.py` (local downloader -> verified bucket uploader).

Credentials come from environment variables:
  AWS_ACCESS_KEY_ID / AWS_SECRET_ACCESS_KEY  (hf-readonly for reads)
  HF_ENDPOINT                                (default: https://Lord731095.s3.hf.co)
  HF_BUCKET                                  (default: lollypop-cloud)
"""

import hashlib
import json
import os
import sqlite3
import tempfile
import threading
import time
from datetime import datetime, timezone
from pathlib import Path
from typing import Optional

import boto3
from botocore.config import Config
from botocore.exceptions import ClientError, NoCredentialsError
from fastapi import FastAPI, HTTPException, Query, Response
from fastapi.responses import StreamingResponse, JSONResponse
import uvicorn

# ---------------------------------------------------------------------------
# Configuration
# ---------------------------------------------------------------------------
BUCKET_ENDPOINT = os.environ.get("HF_ENDPOINT", "https://Lord731095.s3.hf.co")
BUCKET_NAME = os.environ.get("HF_BUCKET", "lollypop-cloud")
AWS_ACCESS_KEY_ID = os.environ.get("AWS_ACCESS_KEY_ID", "")
AWS_SECRET_ACCESS_KEY = os.environ.get("AWS_SECRET_ACCESS_KEY", "")
REGION = os.environ.get("AWS_REGION", "us-east-1")

CATALOGUE_KEY = "catalogues/catalogue-current.sqlite"
MANIFEST_KEY = "manifests/current.json"
MEDIA_PREFIX = "media/"

# Local cache for downloaded catalogue
CACHE_DIR = Path(tempfile.gettempdir()) / "lollypop-cloud-server"
CACHE_DIR.mkdir(parents=True, exist_ok=True)
CATALOGUE_CACHE_PATH = CACHE_DIR / "catalogue.sqlite"
MANIFEST_CACHE_PATH = CACHE_DIR / "manifest.json"

CATALOGUE_REFRESH_INTERVAL = 60  # seconds
_last_catalogue_refresh = 0.0

# ---------------------------------------------------------------------------
# S3 client
# ---------------------------------------------------------------------------
_session = None
_s3_client = None
_s3_lock = threading.Lock()


def get_s3_client():
    global _session, _s3_client
    with _s3_lock:
        if _s3_client is None:
            _session = boto3.Session(
                aws_access_key_id=AWS_ACCESS_KEY_ID or None,
                aws_secret_access_key=AWS_SECRET_ACCESS_KEY or None,
                region_name=REGION,
            )
            _s3_client = _session.client(
                "s3",
                endpoint_url=BUCKET_ENDPOINT,
                config=Config(
                    signature_version="s3v4",
                    retries={"max_attempts": 3},
                ),
            )
        return _s3_client


def s3_get_object(key: str) -> Optional[bytes]:
    """Download an object from the bucket. Returns bytes or None."""
    try:
        client = get_s3_client()
        resp = client.get_object(Bucket=BUCKET_NAME, Key=key)
        return resp["Body"].read()
    except ClientError as e:
        code = e.response.get("Error", {}).get("Code", "")
        if code in ("NoSuchKey", "404", "NotFound"):
            return None
        raise
    except NoCredentialsError:
        raise RuntimeError("No AWS credentials configured")


def s3_head_object(key: str) -> Optional[dict]:
    """Head an object. Returns metadata dict or None."""
    try:
        client = get_s3_client()
        return client.head_object(Bucket=BUCKET_NAME, Key=key)
    except ClientError as e:
        code = e.response.get("Error", {}).get("Code", "")
        if code in ("NoSuchKey", "404", "NotFound"):
            return None
        raise


def s3_stream_object(key: str):
    """Stream an object from the bucket. Yields chunks."""
    client = get_s3_client()
    resp = client.get_object(Bucket=BUCKET_NAME, Key=key)
    return resp["Body"]


# ---------------------------------------------------------------------------
# Catalogue cache
# ---------------------------------------------------------------------------
def _fetch_catalogue_payload(manifest: Optional[dict]) -> Optional[bytes]:
    """Fetch catalogue bytes using manifest -> current pointer -> root bridge."""
    keys = []
    if manifest and manifest.get("catalogue_key"):
        keys.append(manifest["catalogue_key"])
    keys.extend([CATALOGUE_KEY, "catalogue.sqlite"])
    seen = set()
    for key in keys:
        if not key or key in seen:
            continue
        seen.add(key)
        data = s3_get_object(key)
        if data is not None:
            return data
    return None


def _refresh_catalogue_if_needed() -> bool:
    """Download catalogue + manifest from bucket if changed. Returns True if refreshed."""
    global _last_catalogue_refresh
    now = time.time()
    if now - _last_catalogue_refresh < CATALOGUE_REFRESH_INTERVAL:
        return False

    try:
        manifest_data = s3_get_object(MANIFEST_KEY)
        manifest = None
        if manifest_data is not None:
            try:
                manifest = json.loads(manifest_data)
            except json.JSONDecodeError:
                manifest = None
        catalogue_sha = (manifest or {}).get("catalogue_sha256", "")

        # Check if cached catalogue matches
        cached_ok = False
        if catalogue_sha and CATALOGUE_CACHE_PATH.exists() and MANIFEST_CACHE_PATH.exists():
            try:
                cached_manifest = json.loads(MANIFEST_CACHE_PATH.read_text())
                if cached_manifest.get("catalogue_sha256") == catalogue_sha:
                    cached_ok = True
            except Exception:
                pass

        if not cached_ok:
            catalogue_data = _fetch_catalogue_payload(manifest)
            if catalogue_data is None:
                return False
            CATALOGUE_CACHE_PATH.write_bytes(catalogue_data)
            if manifest_data is not None:
                MANIFEST_CACHE_PATH.write_bytes(manifest_data)
            else:
                MANIFEST_CACHE_PATH.unlink(missing_ok=True)
            _last_catalogue_refresh = now
            return True
        _last_catalogue_refresh = now
        return False
    except Exception:
        return False


def _open_catalogue_readonly() -> Optional[sqlite3.Connection]:
    """Open a read-only SQLite connection to the cached catalogue."""
    _refresh_catalogue_if_needed()
    if not CATALOGUE_CACHE_PATH.exists():
        return None
    uri = f"file:{CATALOGUE_CACHE_PATH}?mode=ro"
    conn = sqlite3.connect(uri, uri=True)
    conn.execute("PRAGMA query_only = ON;")
    conn.execute("PRAGMA foreign_keys = ON;")
    return conn


# ---------------------------------------------------------------------------
# FastAPI app
# ---------------------------------------------------------------------------
app = FastAPI(
    title="Lollypop Cloud Media Server",
    description="Serves FLAC music library from HF Storage Bucket",
    version="1.0.0",
)


@app.get("/health")
async def health():
    """Health check. Returns bucket connectivity and catalogue status."""
    try:
        client = get_s3_client()
        client.head_object(Bucket=BUCKET_NAME, Key=MANIFEST_KEY)
        manifest_ok = True
    except Exception:
        manifest_ok = False

    _refresh_catalogue_if_needed()
    catalogue_exists = CATALOGUE_CACHE_PATH.exists()

    return {
        "status": "ok",
        "bucket": BUCKET_NAME,
        "endpoint": BUCKET_ENDPOINT,
        "manifest_available": manifest_ok,
        "catalogue_cached": catalogue_exists,
    }


@app.get("/manifest")
async def get_manifest():
    """Return the current manifest JSON."""
    data = s3_get_object(MANIFEST_KEY)
    if data is None:
        raise HTTPException(status_code=404, detail="manifest not found")
    return JSONResponse(content=json.loads(data))


@app.get("/catalogue/download")
async def download_catalogue():
    """Download the catalogue SQLite file."""
    manifest = None
    manifest_data = s3_get_object(MANIFEST_KEY)
    if manifest_data is not None:
        try:
            manifest = json.loads(manifest_data)
        except json.JSONDecodeError:
            manifest = None
    data = _fetch_catalogue_payload(manifest)
    if data is None:
        raise HTTPException(status_code=404, detail="catalogue not found")
    return Response(
        content=data,
        media_type="application/x-sqlite3",
        headers={"Content-Disposition": f"attachment; filename=catalogue.sqlite"},
    )


@app.get("/search")
async def search_tracks(q: str = Query(..., min_length=1, description="Search text")):
    """LIKE search on title, artist, album."""
    _refresh_catalogue_if_needed()
    conn = _open_catalogue_readonly()
    if conn is None:
        raise HTTPException(status_code=404, detail="catalogue not available")
    try:
        pattern = f"%{q}%"
        rows = conn.execute(
            """
            SELECT t.id, t.file_sha256, t.title, t.artist, t.album,
                   t.album_artist, t.genre, t.track_no, t.disc_no, t.year,
                   t.artwork_sha256, f.size, f.repository_path,
                   fa.repository_path
            FROM tracks t
            JOIN files f ON f.sha256 = t.file_sha256
            LEFT JOIN files fa ON fa.sha256 = t.artwork_sha256
            WHERE t.title LIKE ? OR t.artist LIKE ? OR t.album LIKE ?
            LIMIT 100
            """,
            (pattern, pattern, pattern),
        ).fetchall()
        results = []
        for row in rows:
            artwork_repo_path = row[13]
            results.append(
                {
                    "id": row[0],
                    "file_sha256": row[1],
                    "title": row[2],
                    "artist": row[3],
                    "album": row[4],
                    "album_artist": row[5],
                    "genre": row[6],
                    "track_no": row[7],
                    "disc_no": row[8],
                    "year": row[9],
                    "artwork_sha256": row[10],
                    "artwork_url": (
                        f"/artwork/{artwork_repo_path[len('artwork/'):]}"
                        if artwork_repo_path and artwork_repo_path.startswith("artwork/")
                        else None
                    ),
                    "size": row[11],
                    "repository_path": row[12],
                    "media_url": f"/media/{row[1]}.flac",
                }
            )
        return {"query": q, "count": len(results), "results": results}
    finally:
        conn.close()


@app.get("/track/{sha256}")
async def get_track(sha256: str):
    """Get track metadata by SHA-256."""
    _refresh_catalogue_if_needed()
    conn = _open_catalogue_readonly()
    if conn is None:
        raise HTTPException(status_code=404, detail="catalogue not available")
    try:
        row = conn.execute(
            """
            SELECT t.id, t.file_sha256, t.title, t.artist, t.album,
                   t.album_artist, t.genre, t.track_no, t.disc_no, t.year,
                   t.artwork_sha256, f.size, f.repository_path,
                   fa.repository_path
            FROM tracks t
            JOIN files f ON f.sha256 = t.file_sha256
            LEFT JOIN files fa ON fa.sha256 = t.artwork_sha256
            WHERE t.id = ? LIMIT 1
            """,
            (sha256,),
        ).fetchone()
        if row is None:
            raise HTTPException(status_code=404, detail="track not found")
        artwork_repo_path = row[13]
        return {
            "id": row[0],
            "file_sha256": row[1],
            "title": row[2],
            "artist": row[3],
            "album": row[4],
            "album_artist": row[5],
            "genre": row[6],
            "track_no": row[7],
            "disc_no": row[8],
            "year": row[9],
            "artwork_sha256": row[10],
            "artwork_url": (
                f"/artwork/{artwork_repo_path[len('artwork/'):]}"
                if artwork_repo_path and artwork_repo_path.startswith("artwork/")
                else None
            ),
            "size": row[11],
            "repository_path": row[12],
            "media_url": f"/media/{row[1]}.flac",
        }
    finally:
        conn.close()


@app.get("/media/{sha256}.flac")
async def get_media(sha256: str):
    """Stream a FLAC media file from the bucket."""
    key = f"media/{sha256}.flac"
    head = s3_head_object(key)
    if head is None:
        raise HTTPException(status_code=404, detail="media not found")

    def iter_file():
        stream = s3_stream_object(key)
        for chunk in stream.iter_chunks(chunk_size=1024 * 1024):
            yield chunk

    return StreamingResponse(
        iter_file(),
        media_type="audio/flac",
        headers={
            "Content-Length": str(head.get("ContentLength", 0)),
            "Accept-Ranges": "bytes",
        },
    )


@app.get("/artwork/{path:path}")
async def get_artwork(path: str):
    """Serve embedded cover art from the bucket.

    The path is looked up directly as artwork/<path> in the bucket, so it works
    regardless of whether the object was stored under a SHA-256 or a track UUID.
    """
    key = f"artwork/{path}"
    head = s3_head_object(key)
    if head is None:
        raise HTTPException(status_code=404, detail="artwork not found")

    def iter_file():
        stream = s3_stream_object(key)
        for chunk in stream.iter_chunks(chunk_size=1024 * 1024):
            yield chunk

    ext = key.rsplit(".", 1)[-1].lower() if "." in key else ""
    content_types = {
        "jpg": "image/jpeg",
        "jpeg": "image/jpeg",
        "png": "image/png",
        "webp": "image/webp",
    }
    media_type = content_types.get(ext, "application/octet-stream")
    return StreamingResponse(
        iter_file(),
        media_type=media_type,
        headers={
            "Content-Length": str(head.get("ContentLength", 0)),
            "Accept-Ranges": "bytes",
        },
    )


@app.get("/")
async def root():
    return {
        "service": "Lollypop Cloud Media Server",
        "version": "1.0.0",
        "bucket": BUCKET_NAME,
        "endpoints": {
            "health": "/health",
            "manifest": "/manifest",
            "catalogue_download": "/catalogue/download",
            "search": "/search?q=...",
            "track": "/track/{sha256}",
            "media": "/media/{sha256}.flac",
            "artwork": "/artwork/{path}",
        },
    }


if __name__ == "__main__":
    uvicorn.run(app, host="0.0.0.0", port=int(os.environ.get("PORT", "7860")))
