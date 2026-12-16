# Releasing amiagent

The release is built on the Mac and verified on a real Amiga. Nothing here is
automated on purpose — the archive is small and the checks are the kind a
script cannot do (does the icon show its tool types, does the thing start).

## 1. Bump and build

- `agent/proto.h` — `AMIAGENT_VERSION`.
- `cd agent && make clean && make` → 68000 build; keep `amiagent`, `amimon`,
  `amimon-mui`.
- `make clean && make CPU=68020` → rename each to `*.020`.
- Copy all six binaries into `dist/stage/amiagent/`.

> **Check the version inside the archive, not just that it packed.** The copy
> into `dist/stage` is manual, so the archive can happily ship the previous
> binary. `strings dist/stage/amiagent/amiagent | grep '^amiagent 0\.'` — or
> ask the running agent for its version once it is installed.

## 2. Icons

`tools/mkicon/mkicon.py` writes them. The `amiagent` tool icon carries the
tool types a Workbench user configures it with, all shipped inactive (the
Workbench convention: wrapped in parentheses), plus a stack:

```sh
python3 tools/mkicon/mkicon.py dist/stage/amiagent/amiagent.info tool \
    --stack 16384 \
    --tt "(TOKEN=put-your-secret-here)" \
    --tt "(PORT=7846)" \
    --tt "(VERBOSE)" \
    --tt "(STARTDELAY=10)" \
    --tt "(WAITNET=60)" \
    --tt "(CX_PRIORITY=0)" \
    --tt "(DONOTWAIT)"
```

## 3. Documents in the archive

- `dist/stage/amiagent/README.txt` — the user-facing one; add a "New in x.y.z"
  section at the top.
- `dist/stage/amiagent/PROTOCOL.md` — copy of the repo's, if it changed.

## 4. Pack

`tools/lhapack` builds the `.lha` (macOS has no LHA *writer* — Homebrew's `lha`
is Lhasa, extract-only). Result goes to `dist/amiagent-x.y.z.lha`.

## 5. Verify on hardware

Install the archive on a real machine and start the agent from it. Both ways:
from a Shell, and by double-clicking the icon. See the fleet in the vault note.

## 6. Publish

### GitHub

Release with the `.lha` attached; update the download link in `README.md`.

### amipkg

Update the catalog entry so `amipkg install amiagent` gets the new version.

### Aminet

Two routes, and they are not equivalent.

**The web form**, `aminet.net/upload` — upload `dist/amiagent-x.y.z.lha` and
`dist/amiagent-x.y.z.readme`, and set the form's own replace field.

**Anonymous FTP**, `ftp://main.aminet.net/new/`, email as the password — used
for 0.13.0 on 2026-09-07 because the browser was unavailable:

```sh
for f in dist/amiagent-x.y.z.readme dist/amiagent-x.y.z.lha; do
    curl --user "anonymous:thomas@amiga-imager.com" \
         -T "$f" "ftp://main.aminet.net/new/$(basename "$f")"
done
```

(No `--ftp-pasv`: passive is curl's default, and curl 8.x no longer knows the
flag — measured 2026-12-04 with the 0.17.0 upload.)

Both files, `.readme` first. FTP `226` means the transfer completed; the
directory itself lists empty, because it is a write-only drop box.

> **ANSWERED, and the answer is no. USE THE FORM.** On the FTP path there is
> no replace field, and the `.readme`'s `Replaces:` line **is not enough on its
> own**: amiagent 0.13.0 went up by FTP on 2026-09-07 with a correct
> `Replaces: comm/net/amiagent-0.12.0.lha`, cleared moderation on 09-08, and
> **0.12.0 is still listed beside it** — precisely the two-versions-side-by-side
> failure djbase reported on 10 Aug.
>
> So FTP is for when the form is unavailable, and it leaves you owing a
> cleanup: ask Aminet to remove the superseded archive, and prefer the form
> next time.

> **…except the form is currently unavailable** (checked 2026-09-11):
> `aminet.net/upload` answers *"Web upload form is currently under
> maintainance. Please use FTP for now."* So FTP is not the fallback at the
> moment, it is the only route — which means **every upload made now owes a
> cleanup mail**, and "use the form" is advice you cannot take. Check the page
> before assuming either way; this is the kind of thing that changes back
> without an announcement.

**Asking for the old archive to be removed.** Mail `aminet@aminet.net`, naming
the full paths of both the `.lha` and the `.readme`, the archive that
supersedes them, and the `Uploader:` address on the originals. Keep it short —
these are volunteers doing it by hand:

```
Please remove the superseded archive

    comm/net/amiagent-<old>.lha
    comm/net/amiagent-<old>.readme

The current version, comm/net/amiagent-<new>.lha, was uploaded on <date>. Its
.readme carries Replaces: comm/net/amiagent-<old>.lha, but both are still listed.
Uploader and author on both is <the Uploader: address>.
```

> **Set the replace — with the wildcard.** The `.readme` must carry exactly
> this line, and the upload form's replace field (when the form is up) the
> same pattern:
>
> ```
> Replaces:     comm/net/amiagent-*
> ```
>
> Not `amiagent-<previous>.lha`: the archive name carries the version, so
> naming one predecessor leaves every older one listed. djbase asked for the
> wildcard on 2026-12-14, with five versions (0.13.1 – 0.17.0) side by side.
> It is the same line every release — nothing to fill in, nothing to forget.
>
> Without it Aminet keeps every version ever uploaded side by side instead of
> only the current one, and users downloading "amiagent" get whichever one they
> happened to click. Reported by djbase, 2026-08-10.

The other `.readme` header fields, for reference:

```
Short:        Lets another machine control your Amiga
Uploader:     thomas@amiga-imager.com (Thomas Luebker)
Author:       thomas@amiga-imager.com (Thomas Luebker)
Type:         comm/net
Version:      x.y.z
Replaces:     comm/net/amiagent-*
Architecture: m68k-amigaos >= 2.0
Distribution: Aminet
URL:          https://amiga-imager.com
```

Check afterwards that `aminet.net/search?query=amiagent` lists exactly one
archive.

## 7. Write it down

- Vault note `20 - Private/Retro Computing/Projects/amimcp.md` — `## Status`,
  `## Next Actions`, `updated:`.
- `/Volumes/AmigaShare/amimcp` — copy the new build there straight away; that
  share is how the fleet picks builds up.
