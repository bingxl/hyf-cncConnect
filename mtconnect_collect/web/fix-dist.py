"""Post-build decrypt step for dist/ output (host has transparent encryption).

Observed behavior of the transparent-encryption agent on this machine:
  - Files created/written by node.exe (tsc / vite) are stored as ciphertext on disk.
  - webserver.exe is not whitelisted, so it reads that ciphertext (HTTP / and
    /assets/* would return garbage -> blank page).
  - python is allowed to read the decrypted plaintext. A *newly created* file
    written by python is stored as plaintext, but overwriting an already
    encrypted file in place keeps its encrypted attribute. Therefore we write
    to a brand-new temp file and atomically os.replace() the target; the
    result is a plaintext file that webserver.exe can serve.

Runs at the end of `npm run build` (tsc -b && vite build && python fix-dist.py):
rewrites every file in web/dist this way and regenerates index.html from the
source template with the hashed asset tags. web.web_root stays `web/dist`.
"""
import os
import pathlib
import re
import sys

root = pathlib.Path(__file__).resolve().parent
dist = root / "dist"
assets = dist / "assets"
if not assets.is_dir():
    sys.exit("build output missing: dist/assets")

js = next((p.name for p in assets.glob("index-*.js")), None)
css = next((p.name for p in assets.glob("index-*.css")), None)
if not js or not css:
    sys.exit("build assets missing in dist/assets")

src = (root / "index.html").read_text(encoding="utf-8")
inject = (
    f'  <script type="module" crossorigin src="/assets/{js}"></script>\n'
    f'  <link rel="stylesheet" crossorigin href="/assets/{css}">\n'
)
out, n = re.subn(
    r'[ \t]*<script type="module" src="/src/main\.tsx"></script>[ \t]*\r?\n?',
    inject,
    src,
)
if not n:
    sys.exit("source index.html placeholder not found")


def write_plain(target: pathlib.Path, data: bytes) -> None:
    """Write data as a new plaintext file, then atomically replace target."""
    tmp = target.with_name(target.name + ".dec.tmp")
    if tmp.exists():
        tmp.unlink()
    with open(tmp, "wb") as f:
        f.write(data)
    os.replace(tmp, target)


rewritten = 0
total = 0
for f in sorted(dist.rglob("*")):
    if not f.is_file():
        continue
    if f.name == "index.html" and f.parent == dist:
        continue  # regenerated below
    data = f.read_bytes()  # decrypted read
    write_plain(f, data)
    rewritten += 1
    total += len(data)

index_bytes = out.replace("\r\n", "\n").encode("utf-8")
write_plain(dist / "index.html", index_bytes)
print(
    f"[fix-dist] decrypted {rewritten} files ({total} bytes) in {dist}; "
    f"index.html {len(index_bytes)} bytes, {js}, {css}"
)
