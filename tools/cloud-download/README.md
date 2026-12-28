# tools/cloud-download — YouTube → FLAC → HF bucket (Colab / Kaggle friendly)

Self-contained replacement for the `music.sh` / `download.py` pipeline that the
GitHub Actions workflow pulls from the HF bucket. It downloads audio as FLAC,
hashes every file, and writes one `catalogue.json` — which is the only thing you
really need to keep.

## What it does

1. `pip install yt-dlp` + system `ffmpeg`
2. Downloads a YouTube URL / playlist / search query
3. Remuxes to FLAC (lossless) via ffmpeg
4. Computes SHA-256 of each FLAC → names it `<sha256>.flac` (content-addressed,
   so duplicates are naturally deduped — same convention as the workflow's
   `media/${sha}.flac`)
5. Writes `catalogue.json` listing every track: sha256, file, size, title,
   artist, album, duration, source URL
6. You upload the FLACs to the HF Storage Bucket, delete the local FLACs, and
   download `catalogue.json` back when done

## Usage (any Python machine — Colab, Kaggle, local, GH Actions)

```bash
# single track
python tools/cloud-download/download_flacs.py \
    --input "https://youtu.be/dQw4w9WgXcQ" \
    --output-dir ./flacs --catalogue-out ./catalogue.json

# album / playlist (download every entry)
python tools/cloud-download/download_flacs.py \
    --input "https://youtube.com/playlist?list=..." \
    --album --output-dir ./flacs --catalogue-out ./catalogue.json

# search text instead of a URL
python tools/cloud-download/download_flacs.py \
    --input "Artist Name - Song Title"
```

Output layout:

```
flacs/
  <sha256>.flac
catalogue.json
```

## Uploading the FLACs to Hugging Face (S3-compatible bucket)

The HF Storage Bucket exposes an S3 endpoint, so the same `aws` commands from
the repo's GitHub Actions workflow work in Colab/Kaggle:

```bash
pip install boto3 awscli
mkdir -p ~/.aws
printf '[hf-write]\naws_access_key_id = %s\naws_secret_access_key = %s\n' \
    "$HF_WRITE_ACCESS_KEY" "$HF_WRITE_SECRET_KEY" > ~/.aws/credentials
chmod 600 ~/.aws/credentials

aws --profile hf-write \
    --endpoint-url https://Lord731095.s3.hf.co \
    s3 cp ./flacs/ s3://lollypop-cloud/media/ \
    --recursive --content-type audio/flac --quiet
```

Each file lands at `s3://lollypop-cloud/media/<sha256>.flac`.

## Downloading the catalogue back (and anything else you want to keep)

```bash
aws --profile hf-readonly \
    --endpoint-url https://Lord731095.s3.hf.co \
    s3 cp s3://lollypop-cloud/catalogues/catalogue-<gen>.sqlite ./catalogue.sqlite
aws --profile hf-readonly \
    --endpoint-url https://Lord731095.s3.hf.co \
    s3 cp s3://lollypop-cloud/manifests/current.json ./manifest.json
```

Or just grab `catalogue.json` straight from the notebook's file browser before
the runtime dies.

## Colab specifics

- Runtime limit: ~90 minutes, and idle runtimes get reclaimed. Do the whole
  download → hash → upload → grab-catalogue flow in one session.
- Disk is ephemeral: when the runtime disconnects, `flacs/` and `catalogue.json`
  are gone unless you uploaded them to HF or downloaded them to your browser.
- YouTube sometimes throttles/blocks yt-dlp from Colab IP ranges (bot
  detection). If downloads start failing, that's the cause — not the script.
- Store HF keys in **Colab Secrets** (left sidebar 🔑), never hard-coded:
  ```python
  from google.colab import userdata
  ak = userdata.get("HF_WRITE_ACCESS_KEY")
  sk = userdata.get("HF_WRITE_SECRET_KEY")
  ```

## Kaggle specifics

- Enable **Internet** in the notebook settings (otherwise yt-dlp can't reach
  YouTube and the S3 endpoint).
- Output size limit applies; pull `catalogue.json` (and any FLACs you want)
  out before the session ends.
- Kaggle secrets/env vars are the right place for HF keys.

## Relationship to the existing repo code

- `.github/workflows/cloud-music-download.yml` — the GH Actions version of this
  same pipeline (downloads `music.sh` from the HF bucket, runs it, hashes
  `sha256sum`, uploads `media/${sha}.flac`, cleans local files).
- `tools/cloud-publisher/publisher.cpp` — the C++ standalone that scans a local
  library, assigns stable `remote_track_id`s, builds the catalogue SQLite +
  manifest, and uploads via the AWS CLI. Use this when you want the full
  catalogue/manifest layer rather than plain `media/<sha>.flac` objects.
- `backend/src/remote/huggingface_repository_client.cpp` — how the Lollypop
  client reads from the bucket (S3-compatible GET).

If you just want to prove "Colab can download FLACs and push them to HF", this
script + the two `aws` commands above is enough. The catalogue JSON is the
small thing you keep; the actual FLACs live on HF after upload.
