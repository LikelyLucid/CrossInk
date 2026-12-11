#!/usr/bin/env python3
"""Convert Anki .apkg decks to/from CrossInk's on-device flashcard format.

PC-side companion for the CrossInk Japanese flashcards fork. The ESP32-C3
firmware deliberately does NOT parse .apkg files (ZIP + SQLite); this tool
runs where she already has Anki (desktop/phone-export workflow):

    # Anki desktop -> device deck folder (copy the folder to the SD card
    # under /.crosspoint/flashcards/<deck>/, or upload via File Transfer)
    python scripts/anki_apkg_tools.py import deck.apkg -o flashcards/MyDeck

    # device -> Anki: after studying, the reader writes an export TSV.
    # Merge the scheduling back into a copy of the original .apkg and
    # re-import that file in Anki.
    python scripts/anki_apkg_tools.py merge-back deck.apkg progress.tsv -o deck-updated.apkg

Only the standard library is used (zipfile, sqlite3, json, html.parser).

.apkg support: legacy schema-11 packages (collection.anki2). When exporting
from recent Anki, tick "Support older Anki versions" so the package stays
readable here. Newer packages that only carry a zstd-compressed
collection.anki21 database are rejected with an explanation.

Device deck format (v1), all files UTF-8, TAB separated, fields escape
backslash/tab/newline as \\, \\t, \\n:

    deck.tsv    key<TAB>value metadata lines
    cards.tsv   card_id<TAB>note_guid<TAB>front<TAB>reading<TAB>back<TAB>example<TAB>example_reading<TAB>media
    state.tsv   card_id<TAB>epoch_due<TAB>interval_minutes<TAB>ease_x1000<TAB>reps<TAB>lapses<TAB>state
                state: 0=new 1=learning 2=review 3=relearning (mirrors Anki card types)
    media/      image files referenced from cards (copied out of the .apkg)
"""

import argparse
import html
import json
import re
import sqlite3
import sys
import tempfile
import time
import zipfile
from html.parser import HTMLParser
from pathlib import Path

FORMAT_VERSION = "1"

# Structured field-name heuristics, first match wins (case-insensitive).
FIELD_ROLES = {
    "front": ["expression", "front", "japanese", "kanji", "word", "term", "hanzi", "chinese"],
    "reading": ["reading", "kana", "furigana", "pronunciation", "pinyin", "hiragana"],
    "back": ["meaning", "back", "english", "definition", "translation", "gloss"],
    "example": ["example", "sentence", "cloze", "text"],
    "example_reading": ["examplereading", "examplekana", "sentencereading"],
}


# --------------------------------------------------------------------------
# text helpers
# --------------------------------------------------------------------------

class _TextExtractor(HTMLParser):
    """HTML -> plain text, block elements become newlines."""

    BLOCK = {"div", "p", "br", "li", "tr"}

    def __init__(self):
        super().__init__(convert_charrefs=True)
        self.parts = []

    def handle_starttag(self, tag, attrs):
        if tag in self.BLOCK:
            self.parts.append("\n")
        if tag == "img":
            src = dict(attrs).get("src", "")
            if src:
                self.parts.append(f" [image:{src}] ")

    def handle_endtag(self, tag):
        if tag in self.BLOCK:
            self.parts.append("\n")

    def handle_data(self, data):
        self.parts.append(data)


def html_to_text(value):
    """Convert an Anki field (HTML) to clean plain text, one line per block."""
    if not value:
        return ""
    value = re.sub(r"\[sound:[^\]]+\]", "", value)  # device has no audio (MVP)
    parser = _TextExtractor()
    try:
        parser.feed(value)
        parser.close()
    except Exception:
        return html.unescape(re.sub(r"<[^>]+>", " ", value))
    lines = []
    for line in "".join(parser.parts).splitlines():
        line = re.sub(r"[ \t]+", " ", line).strip()
        if line:
            lines.append(line)
    return "\n".join(lines)


def find_media_refs(value):
    """Image filenames referenced by an Anki field."""
    if not value:
        return []
    return re.findall(r'<img[^>]+src="([^"]+)"', value)


_CLOZE_RE = re.compile(r"\{\{c(\d+)::(.*?)::(.*?)\}\}|\{\{c(\d+)::(.*?)\}\}", re.S)


def render_cloze(text):
    """{{c1::answer::hint}} -> […], returns (blanked_text, [answers])."""
    answers = []

    def repl(m):
        answer = m.group(2) if m.group(2) is not None else m.group(5)
        hint = m.group(3)
        answers.append(answer)
        return f"[{'…' if not hint else '…' + hint}]"

    return _CLOZE_RE.sub(repl, text), answers


def render_template(template, fields):
    """Minimal Anki template subset: {{Field}}, {{#Field}}...{{/Field}},
    {{^Field}}...{{/Field}}, and {{filter:...}} is left as the raw field.

    Nested conditionals are resolved innermost-first by repeated passes.
    """
    result = template or ""
    for _ in range(20):
        m = re.search(r"\{\{([#^])([^}]+)\}\}(.*?)\{\{/\2\}\}", result, re.S)
        if not m:
            break
        invert, name, body = m.group(1), m.group(2).strip(), m.group(3)
        value = fields.get(name, "")
        keep = bool(value.strip()) if invert == "^" else bool(value.strip())
        if invert == "^":
            keep = not keep
        result = result[: m.start()] + (body if keep else "") + result[m.end():]

    def sub(m):
        name = m.group(1).strip()
        if ":" in name:  # e.g. {{type:Front}} / {{cloze:Front}} — best effort raw field
            name = name.split(":", 1)[1]
        return fields.get(name, "")

    return re.sub(r"\{\{([^}]+)\}\}", sub, result)


def escape_field(text):
    return (text or "").replace("\\", "\\\\").replace("\t", "\\t").replace("\n", "\\n")


def unescape_field(text):
    out, i = [], 0
    while i < len(text):
        ch = text[i]
        if ch == "\\" and i + 1 < len(text):
            nxt = text[i + 1]
            out.append({"n": "\n", "t": "\t", "\\": "\\"}.get(nxt, nxt))
            i += 2
        else:
            out.append(ch)
            i += 1
    return "".join(out)


# --------------------------------------------------------------------------
# .apkg reading
# --------------------------------------------------------------------------

def anki_today(now_epoch):
    """Anki's day counter for review due dates. The absolute epoch cancels
    out when we only use *differences* (due_day - today), so an approximate
    rollover hour is harmless for migration."""
    return int((now_epoch - 4 * 3600) // 86400)


class Apkg:
    def __init__(self, path):
        self.path = Path(path)
        self.zf = zipfile.ZipFile(self.path)
        names = self.zf.namelist()
        if "collection.anki2" in names:
            self.db_name = "collection.anki2"
        elif "collection.anki21" in names or "collection.anki21b" in names:
            raise SystemExit(
                "This .apkg uses the newer zstd-compressed database format, "
                "which this tool cannot read yet. Re-export from Anki with "
                "'Support older Anki versions' ticked and try again."
            )
        else:
            raise SystemExit(f"{self.path}: no collection database found (not an .apkg?)")
        self.media = {}
        if "media" in names:
            try:
                self.media = json.loads(self.zf.read("media").decode("utf-8"))
            except Exception:
                self.media = {}
        self._tmp = tempfile.NamedTemporaryFile(suffix=".anki2", delete=False)
        self._tmp.write(self.zf.read(self.db_name))
        self._tmp.close()
        self.con = sqlite3.connect(f"file:{self._tmp.name}?mode=ro", uri=True)
        self.con.row_factory = sqlite3.Row

    def close(self):
        self.con.close()
        Path(self._tmp.name).unlink(missing_ok=True)
        self.zf.close()

    def models(self):
        row = self.con.execute("SELECT models FROM col LIMIT 1").fetchone()
        return json.loads(row["models"]) if row else {}

    def decks(self):
        row = self.con.execute("SELECT decks FROM col LIMIT 1").fetchone()
        return json.loads(row["decks"]) if row else {}

    def notes(self):
        return self.con.execute(
            "SELECT id, guid, mid, flds FROM notes ORDER BY id"
        ).fetchall()

    def cards(self):
        return self.con.execute(
            "SELECT id, nid, did, ord, type, queue, due, ivl, factor, reps, lapses "
            "FROM cards ORDER BY id"
        ).fetchall()

    def media_bytes_for(self, filename):
        """Bytes of a media file by its real filename, or None."""
        for num, name in self.media.items():
            if name == filename:
                data_name = num
                try:
                    return self.zf.read(data_name)
                except KeyError:
                    return None
        return None


def pick_field(field_names, role, fallback_index):
    wanted = FIELD_ROLES[role]
    lower = [n.lower() for n in field_names]
    for w in wanted:
        if w in lower:
            return lower.index(w)
    return fallback_index if fallback_index < len(field_names) else -1


# --------------------------------------------------------------------------
# import: .apkg -> device deck folder
# --------------------------------------------------------------------------

def migrate_state(card, now_epoch):
    """Anki card row -> (due_epoch, interval_minutes, ease_x1000, reps, lapses, state)."""
    ctype = card["type"] or 0
    ivl_days = card["ivl"] or 0
    interval_minutes = max(0, int(ivl_days * 1440))
    ease = card["factor"] or 2500  # Anki stores ease*10 (2500 == 2.5); new cards use 0
    if ctype == 0:  # new: due is the new-card position, treat as due now, ordered later
        return (now_epoch, 0, 2500, 0, 0, 0)
    if ctype == 2:  # review: due is a day counter; only the difference matters
        remaining_days = (card["due"] or 0) - anki_today(now_epoch)
        due_epoch = now_epoch + remaining_days * 86400
        return (due_epoch, interval_minutes, ease, card["reps"] or 0, card["lapses"] or 0, 2)
    # learning (1) / relearning (3): due is epoch seconds. The remaining
    # time until due is the interval that matters here; Anki's ivl for
    # learning cards is a step length in seconds, so only use it as a
    # fallback when the due time is already past.
    due_epoch = card["due"] or now_epoch
    if due_epoch > now_epoch:
        interval_minutes = max(1, (due_epoch - now_epoch) // 60)
    elif card["ivl"]:
        interval_minutes = max(1, int(card["ivl"]) // 60)
    return (due_epoch, interval_minutes, ease if card["factor"] else 2500,
            card["reps"] or 0, card["lapses"] or 0, ctype)


def do_import(apkg_path, out_dir, field_map=None):
    pkg = Apkg(apkg_path)
    try:
        models = pkg.models()
        notes = {n["id"]: n for n in pkg.notes()}
        now_epoch = int(time.time())
        out_dir = Path(out_dir)
        (out_dir / "media").mkdir(parents=True, exist_ok=True)

        card_lines, state_lines = [], []
        media_copied = set()
        for card in pkg.cards():
            note = notes.get(card["nid"])
            if note is None:
                continue
            model = models.get(str(note["mid"]), {})
            field_names = [f["name"] for f in model.get("flds", [])]
            values = note["flds"].split("\x1f")
            while len(values) < len(field_names):
                values.append("")
            fields = dict(zip(field_names, values))

            overrides = field_map or {}

            def idx(role, fallback):
                if role in overrides and overrides[role] in field_names:
                    return field_names.index(overrides[role])
                return pick_field(field_names, role, fallback)

            def text_of(role, fallback):
                i = idx(role, fallback)
                return values[i] if 0 <= i < len(values) else ""

            templates = model.get("tmpls", [])
            tmpl = templates[card["ord"]] if card["ord"] < len(templates) else {}
            qfmt, afmt = tmpl.get("qfmt", ""), tmpl.get("afmt", "")

            raw_front = render_template(qfmt, fields) if qfmt else text_of("front", 0)
            raw_back_full = render_template(afmt, fields) if afmt else text_of("back", 1)
            front, cloze_answers = render_cloze(raw_front)

            front_text = html_to_text(front)
            reading_text = html_to_text(text_of("reading", -1))
            back_text = html_to_text(text_of("back", 1))
            if cloze_answers and not back_text:
                back_text = html_to_text(" ".join(cloze_answers))
            if not back_text and raw_back_full:
                cleaned = html_to_text(re.sub(r"\{\{Front\}\}", "", raw_back_full, flags=re.I))
                if cleaned and cleaned != front_text:
                    back_text = cleaned
            example_text = html_to_text(text_of("example", -1))
            example_reading = html_to_text(text_of("example_reading", -1))
            if cloze_answers and not example_text:
                example_text = html_to_text(raw_front)

            media_refs = []
            for raw in (raw_front, raw_back_full, text_of("example", -1)):
                for ref in find_media_refs(raw):
                    if ref not in media_refs:
                        media_refs.append(ref)
            for ref in media_refs:
                if ref not in media_copied:
                    data = pkg.media_bytes_for(ref)
                    if data is not None:
                        (out_dir / "media" / Path(ref).name).write_bytes(data)
                        media_copied.add(ref)

            due, ivl_min, ease, reps, lapses, state = migrate_state(card, now_epoch)
            card_lines.append("\t".join(map(escape_field, [
                str(card["id"]), note["guid"], front_text, reading_text,
                back_text, example_text, example_reading, ",".join(media_refs),
            ])))
            state_lines.append("\t".join(map(str, [
                card["id"], due, ivl_min, ease, reps, lapses, state,
            ])))

        meta = [
            ("format", FORMAT_VERSION),
            ("name", out_dir.name),
            ("source_apkg", Path(apkg_path).name),
            ("imported_epoch", str(now_epoch)),
            ("cards", str(len(card_lines))),
        ]
        (out_dir / "deck.tsv").write_text(
            "".join(f"{k}\t{v}\n" for k, v in meta), encoding="utf-8")
        (out_dir / "cards.tsv").write_text(
            "".join(line + "\n" for line in card_lines), encoding="utf-8")
        (out_dir / "state.tsv").write_text(
            "".join(line + "\n" for line in state_lines), encoding="utf-8")
        print(f"imported {len(card_lines)} cards -> {out_dir} "
              f"({len(media_copied)} media files)")
    finally:
        pkg.close()


# --------------------------------------------------------------------------
# merge-back: device export TSV -> updated .apkg
# --------------------------------------------------------------------------

# device export.tsv columns: card_id, due_epoch, interval_minutes, ease_x1000,
# reps, lapses, last_grade (1=Again 2=Hard 3=Good 4=Easy, 0=unknown), review_epoch
def do_merge_back(apkg_path, export_tsv, out_path):
    pkg = Apkg(apkg_path)
    db_path = pkg._tmp.name
    db_bytes = None
    con = None
    try:
        pkg.con.close()
        con = sqlite3.connect(db_path)
        row = con.execute("SELECT COALESCE(MAX(id), 0) FROM revlog").fetchone()
        next_revlog_id = row[0] + 1
        now_epoch = int(time.time())
        today = anki_today(now_epoch)
        rows = []
        for line in Path(export_tsv).read_text(encoding="utf-8").splitlines():
            line = line.strip()
            if not line or line.startswith("#"):
                continue
            parts = line.split("\t")
            if len(parts) < 6:
                continue
            rows.append(parts)

        updated = 0
        for parts in rows:
            cid = int(parts[0])
            due_epoch, ivl_min = int(parts[1]), int(parts[2])
            ease_x1000, reps, lapses = int(parts[3]), int(parts[4]), int(parts[5])
            grade = int(parts[6]) if len(parts) > 6 else 0
            review_epoch = int(parts[7]) if len(parts) > 7 else now_epoch
            old = con.execute(
                "SELECT ivl, factor FROM cards WHERE id=?", (cid,)).fetchone()
            if old is None:
                continue
            last_ivl_days = old[0] if old[0] else 0
            if ivl_min < 1440:  # learning / relearning: due is epoch, ivl is seconds
                new_type = 1
                new_due = due_epoch or now_epoch
                new_ivl = max(60, ivl_min * 60)
            else:  # review: due is a day counter, ivl in days
                new_type = 2
                new_ivl = max(1, round(ivl_min / 1440))
                new_due = today + max(0, round((due_epoch - now_epoch) / 86400))
            con.execute(
                "UPDATE cards SET type=?, due=?, ivl=?, factor=?, reps=?, lapses=?, mod=? "
                "WHERE id=?",
                (new_type, new_due, new_ivl, ease_x1000, reps, lapses,
                 int(time.time()), cid))
            if grade in (1, 2, 3, 4):
                # revlog.id must be unique; several reviews can share a second
                rid = max(next_revlog_id, int(review_epoch * 1000))
                next_revlog_id = rid + 1
                con.execute(
                    "INSERT INTO revlog (id, cid, usn, ease, ivl, lastIvl, factor, time, type) "
                    "VALUES (?, ?, -1, ?, ?, ?, ?, ?, ?)",
                    (rid, cid, grade,
                     new_ivl if new_type == 2 else new_ivl // 86400,
                     last_ivl_days, ease_x1000, 0,
                     1 if new_type == 1 else 0))
            updated += 1
        con.commit()
        con.close()
        db_bytes = Path(db_path).read_bytes()
    finally:
        if con is not None:
            con.close()
        pkg.zf.close()
        Path(db_path).unlink(missing_ok=True)

    with zipfile.ZipFile(apkg_path) as zin, \
            zipfile.ZipFile(out_path, "w", zipfile.ZIP_DEFLATED) as zout:
        for item in zin.infolist():
            data = db_bytes if item.filename == pkg.db_name else zin.read(item.filename)
            zout.writestr(item, data)
    print(f"merged {updated} card states -> {out_path}")


# --------------------------------------------------------------------------

def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    sub = parser.add_subparsers(dest="command", required=True)

    p_imp = sub.add_parser("import", help=".apkg -> device deck folder")
    p_imp.add_argument("apkg")
    p_imp.add_argument("-o", "--out", required=True)
    p_imp.add_argument("--field-map", help='JSON like {"front":"Expression","back":"Meaning"}')

    p_merge = sub.add_parser("merge-back", help="device export TSV -> updated .apkg")
    p_merge.add_argument("apkg")
    p_merge.add_argument("export_tsv")
    p_merge.add_argument("-o", "--out", required=True)

    args = parser.parse_args(argv)
    if args.command == "import":
        field_map = json.loads(args.field_map) if args.field_map else None
        do_import(args.apkg, args.out, field_map)
    else:
        do_merge_back(args.apkg, args.export_tsv, args.out)
    return 0


if __name__ == "__main__":
    sys.exit(main())
