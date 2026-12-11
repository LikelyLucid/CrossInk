#!/usr/bin/env python3
"""Synthetic .apkg round-trip test for scripts/anki_apkg_tools.py.

Builds a minimal legacy-schema (v11) .apkg from scratch, imports it to a
device deck folder, simulates a device progress export, merges it back,
and verifies the updated package. Run: python -m unittest discover
    python test/flashcards_anki_tools/test_anki_apkg_tools.py
"""

import json
import sqlite3
import sys
import tempfile
import time
import unittest
import zipfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "scripts"))

import anki_apkg_tools as tools  # noqa: E402


def anki_today(now):
    return int((now - 4 * 3600) // 86400)


def build_apkg(path):
    now = int(time.time())
    con = sqlite3.connect(":memory:")
    con.executescript(
        """
        CREATE TABLE col (id integer primary key, crt integer, mod integer,
            scm integer, ver integer, dty integer, usn integer, ls integer,
            conf text, models text, decks text, dconf text, tags text);
        CREATE TABLE notes (id integer primary key, guid text, mid integer,
            mod integer, usn integer, tags text, flds text, sfwd text,
            csum integer, flags integer, data text);
        CREATE TABLE cards (id integer primary key, nid integer, did integer,
            ord integer, mod integer, usn integer, type integer, queue integer,
            due integer, ivl integer, factor integer, reps integer,
            lapses integer, flags integer, data text);
        CREATE TABLE revlog (id integer primary key, cid integer, usn integer,
            ease integer, ivl integer, lastIvl integer, factor integer,
            time integer, type integer);
        CREATE TABLE graves (usn integer, oid integer, type integer);
        """
    )
    models = {
        "111": {
            "name": "Japanese Recognition",
            "flds": [{"name": n} for n in ("Expression", "Reading", "Meaning", "Example")],
            "tmpls": [{"name": "Card 1", "qfmt": "{{Expression}}",
                       "afmt": "{{FrontSide}}<hr>{{Meaning}}"}],
        },
        "222": {
            "name": "Japanese Cloze",
            "flds": [{"name": n} for n in ("Sentence", "Meaning")],
            "tmpls": [{"name": "Cloze", "qfmt": "{{cloze:Sentence}}",
                       "afmt": "{{cloze:Sentence}}"}],
        },
    }
    decks = {"1": {"name": "Japanese::Core"}}
    con.execute(
        "INSERT INTO col VALUES (1,?,?,?,?,?,?,?,?,?,?,?,?)",
        (now - 86400 * 30, now, 1700000000000, 11, 0, -1, 0, "{}", 
         json.dumps(models), json.dumps(decks), "{}", "{}"),
    )
    notes = [
        (1001, "guidA", 111, '食べる<img src="taberu.png">', "たべる", "to eat", "ご飯を食べる。"),
        (1002, "guidB", 111, "学生", "がくせい", "student", "彼は学生です。"),
        (1003, "guidC", 111, "走る", "はしる", "to run", ""),
        (1004, "guidD", 222, "私は{{c1::学生}}です。", "I am a student."),
    ]
    for nid, guid, mid, *rest in notes:
        flds = "\x1f".join(rest)
        con.execute(
            "INSERT INTO notes VALUES (?,?,?,?,?,?,?,?,?,?,?)",
            (nid, guid, mid, now, -1, "", flds, "", 0, 0, ""),
        )
    today = anki_today(now)
    cards = [
        # id, nid, did, ord, type, queue, due, ivl, factor, reps, lapses
        (2001, 1001, 1, 0, 0, 0, 1, 0, 0, 0, 0),            # new
        (2002, 1002, 1, 0, 2, 2, today + 3, 10, 2500, 5, 1),  # review, due in 3d
        (2003, 1003, 1, 0, 1, 1, now + 600, 600, 0, 1, 0),    # learning, 10 min
        (2004, 1004, 1, 0, 0, 0, 2, 0, 0, 0, 0),            # new cloze
    ]
    for cid, nid, did, ord_, typ, queue, due, ivl, factor, reps, lapses in cards:
        con.execute(
            "INSERT INTO cards VALUES (?,?,?,?,?,?,?,?,?,?,?,?,?,?,?)",
            (cid, nid, did, ord_, now, -1, typ, queue, due, ivl, factor, reps, lapses, 0, ""),
        )
    con.commit()

    db_path = Path(tempfile.mktemp(suffix=".anki2"))
    disk = sqlite3.connect(db_path)
    con.backup(disk)
    disk.close()
    con.close()

    with zipfile.ZipFile(path, "w", zipfile.ZIP_DEFLATED) as zf:
        zf.writestr("collection.anki2", db_path.read_bytes())
        zf.writestr("media", json.dumps({"0": "taberu.png"}))
        zf.writestr("0", b"\x89PNG fake image bytes")
    db_path.unlink(missing_ok=True)
    return now


class RoundTripTest(unittest.TestCase):
    def test_import_and_merge_back(self):
        with tempfile.TemporaryDirectory() as tmp:
            tmp = Path(tmp)
            apkg = tmp / "deck.apkg"
            now = build_apkg(apkg)
            deck_dir = tmp / "MyDeck"

            tools.do_import(str(apkg), str(deck_dir))

            cards = [line.split("\t") for line in
                     (deck_dir / "cards.tsv").read_text(encoding="utf-8").splitlines()]
            state = [line.split("\t") for line in
                     (deck_dir / "state.tsv").read_text(encoding="utf-8").splitlines()]
            self.assertEqual(len(cards), 4)
            by_id = {c[0]: c for c in cards}
            by_state = {s[0]: s for s in state}

            # new card: media kept, due now, state new
            self.assertIn("食べる", by_id["2001"][2])
            self.assertEqual(by_id["2001"][7], "taberu.png")
            self.assertTrue((deck_dir / "media" / "taberu.png").exists())
            self.assertEqual(by_state["2001"][6], "0")

            # review card: due preserved as ~3 days out, interval/ease kept
            due = int(by_state["2002"][1])
            self.assertAlmostEqual(due - now, 3 * 86400, delta=3600)
            self.assertEqual(by_state["2002"][2], str(10 * 1440))
            self.assertEqual(by_state["2002"][3], "2500")
            self.assertEqual(by_state["2002"][6], "2")

            # learning card: due epoch kept, remaining interval in minutes
            self.assertLess(abs(int(by_state["2003"][1]) - (now + 600)), 5)
            self.assertEqual(by_state["2003"][2], "10")

            # cloze: blanked front, answer in example slot
            self.assertIn("[…]", by_id["2004"][2])
            self.assertIn("学生", by_id["2004"][5])

            # simulate device study: card 2002 graded Good -> 12d, ease 2.6;
            # card 2001 Again -> learning 10 min
            export = tmp / "export.tsv"
            export.write_text(
                f"2002\t{now + 12 * 86400}\t{12 * 1440}\t2600\t6\t1\t3\t{now}\n"
                f"2001\t{now + 600}\t10\t2500\t1\t0\t1\t{now}\n",
                encoding="utf-8",
            )
            updated = tmp / "deck-updated.apkg"
            tools.do_merge_back(str(apkg), str(export), str(updated))

            pkg = tools.Apkg(str(updated))
            try:
                rows = {c["id"]: c for c in pkg.cards()}
                self.assertEqual(rows[2002]["type"], 2)
                self.assertEqual(rows[2002]["ivl"], 12)
                self.assertEqual(rows[2002]["factor"], 2600)
                self.assertEqual(rows[2002]["reps"], 6)
                self.assertEqual(rows[2002]["due"], anki_today(now) + 12)
                self.assertEqual(rows[2001]["type"], 1)
                self.assertEqual(rows[2001]["ivl"], 600)

                revlog = pkg.con.execute(
                    "SELECT cid, ease FROM revlog ORDER BY cid").fetchall()
                self.assertEqual([(r["cid"], r["ease"]) for r in revlog],
                                 [(2001, 1), (2002, 3)])

                # untouched media entry survives byte-for-byte
                self.assertEqual(pkg.zf.read("0"), b"\x89PNG fake image bytes")
                self.assertEqual(pkg.zf.read("media"), json.dumps({"0": "taberu.png"}).encode())
            finally:
                pkg.close()


if __name__ == "__main__":
    unittest.main(verbosity=2)
