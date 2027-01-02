#!/usr/bin/env python3
#
# Copyright (C) 2026 Tvheadend Project (https://tvheadend.org)
#
# This program is free software: you can redistribute it and/or modify
# it under the terms of the GNU General Public License as published by
# the Free Software Foundation, version 3 of the License.
#
# This program is distributed in the hope that it will be useful,
# but WITHOUT ANY WARRANTY; without even the implied warranty of
# MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
# GNU General Public License for more details.
#
# You should have received a copy of the GNU General Public License
# along with this program.  If not, see <http://www.gnu.org/licenses/>.
#
"""
Integration tests for the EPG metadata lock and /api/epg/events/enrich API.

Run from the top of the source tree after building Tvheadend:

    python3 support/epg_enrich_test.py
    python3 support/epg_enrich_test.py --binary ./build.linux/tvheadend

The binary path can also be overridden with the TVH_BIN environment variable.
"""

import argparse
import datetime
import json
import os
import shutil
import signal
import socket
import subprocess
import sys
import tempfile
import time
import unittest
import urllib.error
import urllib.parse
import urllib.request


DEFAULT_BINARY = os.environ.get("TVH_BIN", "./build.linux/tvheadend")
TVH_BINARY = DEFAULT_BINARY


def _free_port():
    with socket.socket(socket.AF_INET, socket.SOCK_STREAM) as s:
        s.bind(("127.0.0.1", 0))
        return s.getsockname()[1]


def _fmt_xmltv_ts(ts):
    return datetime.datetime.fromtimestamp(
        ts, datetime.timezone.utc
    ).strftime("%Y%m%d%H%M%S +0000")


class TvheadendInstance:
    def __init__(self, binary, confdir):
        self.binary = binary
        self.confdir = confdir
        self.http_port = _free_port()
        self.htsp_port = _free_port()
        self.base_url = f"http://127.0.0.1:{self.http_port}"
        self.proc = None
        self.log_path = os.path.join(confdir, "tvh.log")
        self._log_file = None

    def start(self, noacl=True, default_config=True):
        args = [
            self.binary,
            "--stderr",
            "--http_port",
            str(self.http_port),
            "--htsp_port",
            str(self.htsp_port),
            "-c",
            self.confdir,
        ]
        if default_config:
            args.insert(1, "-C")
        if noacl:
            args.append("--noacl")
        self._log_file = open(self.log_path, "ab")
        self.proc = subprocess.Popen(
            args, stdout=self._log_file, stderr=subprocess.STDOUT
        )
        deadline = time.time() + 15.0
        while time.time() < deadline:
            if self.proc.poll() is not None:
                raise RuntimeError(
                    f"tvheadend exited early ({self.proc.returncode}): "
                    f"{self.read_log()}"
                )
            try:
                with socket.create_connection(
                    ("127.0.0.1", self.http_port), timeout=0.5
                ):
                    return
            except OSError:
                time.sleep(0.2)
        raise RuntimeError(
            f"tvheadend did not open port {self.http_port}: {self.read_log()}"
        )

    def stop(self):
        if self.proc and self.proc.poll() is None:
            self.proc.send_signal(signal.SIGTERM)
            try:
                self.proc.wait(timeout=10)
            except subprocess.TimeoutExpired:
                self.proc.kill()
                self.proc.wait(timeout=5)
        self.proc = None
        if self._log_file:
            self._log_file.close()
            self._log_file = None

    def read_log(self):
        try:
            with open(self.log_path, "r", encoding="utf-8", errors="replace") as f:
                return f.read()[-4000:]
        except OSError:
            return ""

    def request(self, method, path, data=None, auth=None):
        url = self.base_url + path
        body = None
        headers = {}
        if data is not None:
            body = urllib.parse.urlencode(data).encode("utf-8")
            headers["Content-Type"] = "application/x-www-form-urlencoded"
        req = urllib.request.Request(url, data=body, headers=headers, method=method)

        if auth is not None:
            username, password = auth
            mgr = urllib.request.HTTPPasswordMgrWithDefaultRealm()
            mgr.add_password(None, self.base_url, username, password)
            opener = urllib.request.build_opener(
                urllib.request.HTTPBasicAuthHandler(mgr),
                urllib.request.HTTPDigestAuthHandler(mgr),
            )
            open_fn = opener.open
        else:
            open_fn = urllib.request.urlopen

        try:
            with open_fn(req, timeout=10) as resp:
                return resp.status, resp.read().decode("utf-8")
        except urllib.error.HTTPError as e:
            try:
                return e.code, e.read().decode("utf-8")
            finally:
                e.close()

    def request_json(self, method, path, data=None, auth=None):
        code, body = self.request(method, path, data=data, auth=auth)
        return code, json.loads(body) if body else None

    def send_xmltv(self, xml):
        sock_path = os.path.join(self.confdir, "epggrab", "xmltv.sock")
        deadline = time.time() + 10.0
        while time.time() < deadline and not os.path.exists(sock_path):
            time.sleep(0.1)
        if not os.path.exists(sock_path):
            raise RuntimeError(f"XMLTV socket not found at {sock_path}")
        log_offset = os.path.getsize(self.log_path) if os.path.exists(self.log_path) else 0
        with socket.socket(socket.AF_UNIX, socket.SOCK_STREAM) as s:
            s.connect(sock_path)
            s.sendall(xml.encode("utf-8"))
        deadline = time.time() + 10.0
        while time.time() < deadline:
            try:
                with open(self.log_path, "rb") as f:
                    f.seek(log_offset)
                    if b"broadcasts tot=" in f.read():
                        return
            except OSError:
                pass
            time.sleep(0.05)
        raise RuntimeError(
            f"XMLTV import did not complete within timeout: {self.read_log()}"
        )

    def setup_xmltv_channel(
        self, channel_id="test.de", name="Test ARD", xpath_unique=None
    ):
        code, mods = self.request_json("GET", "/api/epggrab/module/list")
        assert code == 200, mods
        xmltv_uuid = next(
            m["uuid"]
            for m in mods["entries"]
            if "external" in m.get("title", "").lower()
            and "xmltv" in m.get("title", "").lower()
        )
        node = {"uuid": xmltv_uuid, "enabled": True}
        if xpath_unique is not None:
            node["xpath_unique"] = xpath_unique
        code, _ = self.request(
            "POST",
            "/api/idnode/save",
            {"node": json.dumps(node)},
        )
        assert code == 200

        code, ch = self.request_json(
            "POST",
            "/api/channel/create",
            {"conf": json.dumps({"name": name, "enabled": True})},
        )
        assert code == 200, ch
        ch_uuid = ch["uuid"]

        now = int(time.time())
        seed_xml = (
            '<?xml version="1.0" encoding="UTF-8"?>'
            f'<tv><channel id="{channel_id}">'
            f"<display-name>{name}</display-name></channel>"
            f'<programme start="{_fmt_xmltv_ts(now + 3600)}" '
            f'stop="{_fmt_xmltv_ts(now + 7200)}" channel="{channel_id}">'
            '<title lang="de">Seed</title></programme></tv>'
        )
        self.send_xmltv(seed_xml)

        code, gchs = self.request_json("GET", "/api/epggrab/channel/grid")
        assert code == 200 and gchs["entries"], gchs
        gch_uuid = gchs["entries"][0]["uuid"]
        code, _ = self.request(
            "POST",
            "/api/idnode/save",
            {"node": json.dumps({"uuid": gch_uuid, "channels": [ch_uuid]})},
        )
        assert code == 200
        time.sleep(0.3)
        return ch_uuid

    def push_programme(self, channel_id, start_ts, stop_ts, title, desc, lang="de"):
        xml = (
            '<?xml version="1.0" encoding="UTF-8"?>'
            f'<tv><channel id="{channel_id}">'
            "<display-name>Test ARD</display-name></channel>"
            f'<programme start="{_fmt_xmltv_ts(start_ts)}" '
            f'stop="{_fmt_xmltv_ts(stop_ts)}" channel="{channel_id}">'
            f'<title lang="{lang}">{title}</title>'
            f'<desc lang="{lang}">{desc}</desc>'
            "</programme></tv>"
        )
        self.send_xmltv(xml)


class EpgEnrichIntegrationTest(unittest.TestCase):
    def setUp(self):
        if not os.path.isfile(TVH_BINARY) or not os.access(TVH_BINARY, os.X_OK):
            self.fail(f"Tvheadend binary not executable: {TVH_BINARY}")
        self.confdir = tempfile.mkdtemp(prefix="tvh_epg_enrich_")
        self.tvh = TvheadendInstance(TVH_BINARY, self.confdir)

    def tearDown(self):
        self.tvh.stop()
        shutil.rmtree(self.confdir, ignore_errors=True)

    def test_validation_and_atomicity(self):
        self.tvh.start(noacl=True, default_config=True)

        bad_requests = [
            ("missing events", {}),
            ("invalid json", {"events": "{not json"}),
            ("events object not array", {"events": '{"eventId": 1}'}),
            ("missing eventId", {"events": json.dumps([{"title": "X"}])}),
            ("string eventId", {"events": json.dumps([{"eventId": "123"}])}),
            ("negative eventId", {"events": json.dumps([{"eventId": -1}])}),
            ("int lock", {"events": json.dumps([{"eventId": 1, "lock": 0}])}),
            ("int new", {"events": json.dumps([{"eventId": 1, "new": 1}])}),
            ("string repeat", {"events": json.dumps([{"eventId": 1, "repeat": "true"}])}),
            ("genre string list", {"events": json.dumps([{"eventId": 1, "genre": ["drama"]}])}),
            ("genre out of range", {"events": json.dumps([{"eventId": 1, "genre": [256]}])}),
            ("credits list", {"events": json.dumps([{"eventId": 1, "credits": ["a"]}])}),
            ("credits non-string value", {"events": json.dumps([{"eventId": 1, "credits": {"A": 123}}])}),
            ("category int item", {"events": json.dumps([{"eventId": 1, "category": [1]}])}),
            ("starRating out of range", {"events": json.dumps([{"eventId": 1, "starRating": 256}])}),
            ("seasonNumber out of range", {"events": json.dumps([{"eventId": 1, "seasonNumber": 70000}])}),
            ("negative first_aired", {"events": json.dumps([{"eventId": 1, "first_aired": -1}])}),
            ("non-string lang", {"events": json.dumps([{"eventId": 1, "lang": 123}])}),
        ]
        for label, data in bad_requests:
            with self.subTest(case=label):
                code, _ = self.tvh.request("POST", "/api/epg/events/enrich", data)
                self.assertEqual(code, 400, f"{label} returned HTTP {code}")

        # Grid filter strict validation
        code, _ = self.tvh.request("GET", "/api/epg/events/grid?metadataLocked=abc")
        self.assertEqual(code, 400)
        for q in ("", "0", "1"):
            code, _ = self.tvh.request("GET", f"/api/epg/events/grid?metadataLocked={q}")
            self.assertEqual(code, 200)

        # Empty array and non-existent eventId
        code, body = self.tvh.request_json("POST", "/api/epg/events/enrich", {"events": "[]"})
        self.assertEqual(code, 200)
        self.assertEqual(body, {"updated": 0, "unchanged": 0, "notFound": 0})

        code, body = self.tvh.request_json(
            "POST",
            "/api/epg/events/enrich",
            {"events": json.dumps([{"eventId": 999999, "title": "Ghost", "lock": False}])},
        )
        self.assertEqual(code, 200)
        self.assertEqual(body, {"updated": 0, "unchanged": 0, "notFound": 1})

        # All-or-nothing batch atomicity against a real event
        self.tvh.setup_xmltv_channel()
        now = int(time.time())
        self.tvh.push_programme("test.de", now + 3600, now + 7200, "Original", "Orig Desc")
        code, grid = self.tvh.request_json("GET", "/api/epg/events/grid?metadataLocked=0")
        self.assertEqual(code, 200)
        self.assertEqual(grid["totalCount"], 1)
        eid = grid["entries"][0]["eventId"]

        mixed_batch = [
            {"eventId": eid, "title": "ShouldNotApply", "description": "ShouldNotApply"},
            {"eventId": eid, "new": 1},  # invalid: int instead of bool
        ]
        code, _ = self.tvh.request(
            "POST", "/api/epg/events/enrich", {"events": json.dumps(mixed_batch)}
        )
        self.assertEqual(code, 400)

        code, loaded = self.tvh.request_json(
            "GET", f"/api/epg/events/load?eventId={eid}&lang=ger"
        )
        self.assertEqual(code, 200)
        entry = loaded["entries"][0]
        self.assertEqual(entry["title"], "Original")
        self.assertEqual(entry["description"], "Orig Desc")
        self.assertNotIn("metadataLocked", entry)

    def test_acl_requires_admin(self):
        # Bootstrap default config to create users cleanly via Tvheadend's API
        self.tvh.start(noacl=True, default_config=True)

        code, existing_acl = self.tvh.request_json("GET", "/api/access/entry/grid")
        self.assertEqual(code, 200)
        wildcard_uuids = [
            e["uuid"] for e in existing_acl["entries"] if e.get("username") == "*"
        ]

        for username, password, is_admin in (
            ("viewer", "viewerpass", False),
            ("admin", "adminpass", True),
        ):
            code, _ = self.tvh.request_json(
                "POST",
                "/api/access/entry/create",
                {
                    "conf": json.dumps(
                        {
                            "enabled": True,
                            "username": username,
                            "prefix": "0.0.0.0/0,::/0",
                            "webui": True,
                            "admin": is_admin,
                        }
                    )
                },
            )
            self.assertEqual(code, 200)
            code, _ = self.tvh.request_json(
                "POST",
                "/api/passwd/entry/create",
                {
                    "conf": json.dumps(
                        {
                            "enabled": True,
                            "username": username,
                            "password": password,
                        }
                    )
                },
            )
            self.assertEqual(code, 200)

        for uuid in wildcard_uuids:
            code, _ = self.tvh.request(
                "POST", "/api/idnode/delete", {"uuid": json.dumps([uuid])}
            )
            self.assertEqual(code, 200)

        self.tvh.stop()

        # Restart with ACL enforcement active
        self.tvh.start(noacl=False, default_config=False)

        code, _ = self.tvh.request(
            "GET", "/api/epg/events/grid", auth=("viewer", "viewerpass")
        )
        self.assertEqual(code, 200)

        code, _ = self.tvh.request(
            "POST",
            "/api/epg/events/enrich",
            {"events": "[]"},
            auth=("viewer", "viewerpass"),
        )
        self.assertEqual(code, 403)

        code, body = self.tvh.request_json(
            "POST",
            "/api/epg/events/enrich",
            {"events": "[]"},
            auth=("admin", "adminpass"),
        )
        self.assertEqual(code, 200)
        self.assertEqual(body, {"updated": 0, "unchanged": 0, "notFound": 0})

    def test_enrich_xmltv_protection_persistence_and_clear(self):
        self.tvh.start(noacl=True, default_config=True)
        self.tvh.setup_xmltv_channel()

        now = int(time.time())
        start_ts = now + 3600
        stop_ts = start_ts + 5400
        self.tvh.push_programme(
            "test.de", start_ts, stop_ts, "Tatort", "Original Beschreibung", lang="de"
        )

        # Initial event is unlocked
        _, g0 = self.tvh.request_json("GET", "/api/epg/events/grid?metadataLocked=0")
        _, g1 = self.tvh.request_json("GET", "/api/epg/events/grid?metadataLocked=1")
        self.assertEqual(g0["totalCount"], 1)
        self.assertEqual(g1["totalCount"], 0)
        eid = g0["entries"][0]["eventId"]
        self.assertNotIn("metadataLocked", g0["entries"][0])

        # Enrich with all supported fields and add English title while preserving German
        payload = [
            {
                "eventId": eid,
                "lang": "eng",
                "title": "Crime Scene",
                "subtitle": "Episode Sub",
                "summary": "Short sum",
                "description": "Enriched description",
                "image": "https://example.com/img.jpg",
                "imagePoster": "https://example.com/poster.jpg",
                "imageBackdrop": "https://example.com/backdrop.jpg",
                "imageStill": "https://example.com/still.jpg",
                "seasonNumber": 3,
                "seasonCount": 5,
                "episodeNumber": 7,
                "episodeCount": 10,
                "partNumber": 1,
                "partCount": 2,
                "episodeOnscreen": "S03E07",
                "starRating": 8,
                "ageRating": 12,
                "first_aired": 1700000000,
                "copyright_year": 2024,
                "new": True,
                "repeat": False,
                "category": ["Crime", "Drama"],
                "keyword": ["berlin", "detective"],
                "credits": {"Alice": "actor", "Bob": "director"},
                "genre": [16, 32],
            }
        ]
        code, res = self.tvh.request_json(
            "POST", "/api/epg/events/enrich", {"events": json.dumps(payload)}
        )
        self.assertEqual(code, 200)
        self.assertEqual(res, {"updated": 1, "unchanged": 0, "notFound": 0})

        # Idempotent replay reports unchanged
        code, res2 = self.tvh.request_json(
            "POST", "/api/epg/events/enrich", {"events": json.dumps(payload)}
        )
        self.assertEqual(code, 200)
        self.assertEqual(res2, {"updated": 0, "unchanged": 1, "notFound": 0})

        # Verify grid filters and multi-language merge
        _, g0 = self.tvh.request_json("GET", "/api/epg/events/grid?metadataLocked=0")
        _, g1 = self.tvh.request_json("GET", "/api/epg/events/grid?metadataLocked=1")
        self.assertEqual(g0["totalCount"], 0)
        self.assertEqual(g1["totalCount"], 1)

        _, load_ger = self.tvh.request_json(
            "GET", f"/api/epg/events/load?eventId={eid}&lang=ger"
        )
        _, load_eng = self.tvh.request_json(
            "GET", f"/api/epg/events/load?eventId={eid}&lang=eng"
        )
        self.assertEqual(load_ger["entries"][0]["title"], "Tatort")
        ee = load_eng["entries"][0]
        self.assertEqual(ee["title"], "Crime Scene")
        self.assertEqual(ee["subtitle"], "Episode Sub")
        self.assertEqual(ee["summary"], "Short sum")
        self.assertEqual(ee["description"], "Enriched description")
        self.assertEqual(ee["metadataLocked"], 1)
        self.assertEqual(ee["image"], "https://example.com/img.jpg")
        self.assertEqual(ee["imagePoster"], "https://example.com/poster.jpg")
        self.assertEqual(ee["imageBackdrop"], "https://example.com/backdrop.jpg")
        self.assertEqual(ee["imageStill"], "https://example.com/still.jpg")
        self.assertEqual(ee["seasonNumber"], 3)
        self.assertEqual(ee["seasonCount"], 5)
        self.assertEqual(ee["episodeNumber"], 7)
        self.assertEqual(ee["episodeCount"], 10)
        self.assertEqual(ee["partNumber"], 1)
        self.assertEqual(ee["partCount"], 2)
        self.assertEqual(ee["episodeOnscreen"], "S03E07")
        self.assertEqual(ee["starRating"], 8)
        self.assertEqual(ee["ageRating"], 12)
        self.assertEqual(ee["first_aired"], 1700000000)
        self.assertEqual(ee["copyright_year"], 2024)
        self.assertEqual(ee.get("new"), 1)
        self.assertNotIn("repeat", ee)
        self.assertEqual(set(ee["category"]), {"Crime", "Drama"})
        self.assertEqual(set(ee["keyword"]), {"berlin", "detective"})
        self.assertEqual(ee["credits"], {"Alice": "actor", "Bob": "director"})
        self.assertEqual(set(ee["genre"]), {16, 32})

        # Genre-only update must report updated and persist
        code, gres = self.tvh.request_json(
            "POST",
            "/api/epg/events/enrich",
            {"events": json.dumps([{"eventId": eid, "genre": [48]}])},
        )
        self.assertEqual(code, 200)
        self.assertEqual(gres, {"updated": 1, "unchanged": 0, "notFound": 0})
        _, load_g = self.tvh.request_json(
            "GET", f"/api/epg/events/load?eventId={eid}&lang=eng"
        )
        self.assertEqual(load_g["entries"][0]["genre"], [48])

        # Re-sending XMLTV must NOT overwrite the locked event
        self.tvh.push_programme(
            "test.de", start_ts, stop_ts, "Overwritten Title", "Overwritten Desc"
        )
        _, after_xml = self.tvh.request_json(
            "GET", f"/api/epg/events/load?eventId={eid}&lang=eng"
        )
        self.assertEqual(after_xml["entries"][0]["title"], "Crime Scene")
        self.assertEqual(after_xml["entries"][0]["description"], "Enriched description")
        self.assertEqual(after_xml["entries"][0]["metadataLocked"], 1)
        self.assertEqual(after_xml["entries"][0]["genre"], [48])

        # Restart and verify epgdb.v3 persistence + post-restart protection
        self.tvh.stop()
        self.tvh.start(noacl=True, default_config=True)

        _, g1 = self.tvh.request_json(
            "GET", "/api/epg/events/grid?metadataLocked=1&lang=eng"
        )
        self.assertEqual(g1["totalCount"], 1)
        persisted = g1["entries"][0]
        eid = persisted["eventId"]
        self.assertEqual(persisted["metadataLocked"], 1)
        self.assertEqual(persisted["title"], "Crime Scene")
        self.assertEqual(persisted["description"], "Enriched description")
        self.assertEqual(persisted["genre"], [48])
        _, load_ger = self.tvh.request_json(
            "GET", f"/api/epg/events/load?eventId={eid}&lang=ger"
        )
        self.assertEqual(load_ger["entries"][0]["title"], "Tatort")

        self.tvh.push_programme(
            "test.de", start_ts, stop_ts, "PostRestart Overwrite", "Blocked"
        )
        _, after_restart_xml = self.tvh.request_json(
            "GET", f"/api/epg/events/load?eventId={eid}&lang=eng"
        )
        self.assertEqual(after_restart_xml["entries"][0]["title"], "Crime Scene")

        # Explicit clear + unlock; omitted fields remain intact
        clear_payload = [
            {
                "eventId": eid,
                "subtitle": "",
                "summary": "",
                "image": "",
                "imagePoster": "",
                "seasonNumber": 0,
                "episodeNumber": 0,
                "episodeOnscreen": "",
                "category": [],
                "keyword": [],
                "credits": {},
                "genre": [],
                "new": False,
                "lock": False,
            }
        ]
        code, cres = self.tvh.request_json(
            "POST", "/api/epg/events/enrich", {"events": json.dumps(clear_payload)}
        )
        self.assertEqual(code, 200)
        self.assertEqual(cres, {"updated": 1, "unchanged": 0, "notFound": 0})

        _, cleared = self.tvh.request_json(
            "GET", f"/api/epg/events/load?eventId={eid}&lang=eng"
        )
        c = cleared["entries"][0]
        for key in (
            "subtitle",
            "summary",
            "image",
            "imagePoster",
            "seasonNumber",
            "episodeNumber",
            "episodeOnscreen",
            "category",
            "keyword",
            "credits",
            "genre",
            "new",
            "metadataLocked",
        ):
            self.assertNotIn(key, c, f"expected {key} to be cleared: {c}")
        self.assertEqual(c["title"], "Crime Scene")
        self.assertEqual(c["description"], "Enriched description")

        # Once unlocked, XMLTV overwrites normally again
        self.tvh.push_programme(
            "test.de", start_ts, stop_ts, "Unlocked Update", "Unlocked Desc"
        )
        _, g0 = self.tvh.request_json(
            "GET", "/api/epg/events/grid?metadataLocked=0&lang=ger"
        )
        self.assertEqual(g0["totalCount"], 1)
        self.assertEqual(g0["entries"][0]["title"], "Unlocked Update")

    def test_enrich_default_lang(self):
        self.tvh.start(noacl=True, default_config=True)
        self.tvh.setup_xmltv_channel()

        now = int(time.time())
        start_ts = now + 3600
        stop_ts = start_ts + 5400
        self.tvh.push_programme(
            "test.de", start_ts, stop_ts, "Original", "Desc", lang="de"
        )

        _, g0 = self.tvh.request_json("GET", "/api/epg/events/grid?metadataLocked=0")
        self.assertEqual(g0["totalCount"], 1)
        eid = g0["entries"][0]["eventId"]

        # Top-level comma-separated lang with ev["lang"] omitted
        code, res = self.tvh.request_json(
            "POST",
            "/api/epg/events/enrich",
            {
                "lang": "de,en",
                "events": json.dumps([{"eventId": eid, "title": "Top Level DE"}]),
            },
        )
        self.assertEqual(code, 200)
        self.assertEqual(res, {"updated": 1, "unchanged": 0, "notFound": 0})
        _, load_ger = self.tvh.request_json(
            "GET", f"/api/epg/events/load?eventId={eid}&lang=ger"
        )
        self.assertEqual(load_ger["entries"][0]["title"], "Top Level DE")

        # Omitted ev["lang"] and omitted top-level lang fall back to "und"
        code, res = self.tvh.request_json(
            "POST",
            "/api/epg/events/enrich",
            {"events": json.dumps([{"eventId": eid, "summary": "Und Fallback"}])},
        )
        self.assertEqual(code, 200)
        self.assertEqual(res, {"updated": 1, "unchanged": 0, "notFound": 0})
        _, load_und = self.tvh.request_json(
            "GET", f"/api/epg/events/load?eventId={eid}&lang=und"
        )
        self.assertEqual(load_und["entries"][0]["summary"], "Und Fallback")

        # Empty top-level lang with ev["lang"] omitted is accepted cleanly
        code, res = self.tvh.request_json(
            "POST",
            "/api/epg/events/enrich",
            {
                "lang": "",
                "events": json.dumps([{"eventId": eid, "subtitle": "Empty Lang Sub"}]),
            },
        )
        self.assertEqual(code, 200)
        self.assertEqual(res, {"updated": 1, "unchanged": 0, "notFound": 0})
        _, load_sub = self.tvh.request_json(
            "GET", f"/api/epg/events/load?eventId={eid}&lang=und"
        )
        self.assertEqual(load_sub["entries"][0]["subtitle"], "Empty Lang Sub")

    def test_xmltv_unique_id_start_shift_and_auto_unlock(self):
        self.tvh.start(noacl=True, default_config=True)
        self.tvh.setup_xmltv_channel(
            xpath_unique="/episode-num[@system=dd_progid]/text()"
        )

        now = int(time.time())
        start_ts = now + 7200
        stop_ts = start_ts + 3600

        def push_with_uid(start, stop, title, desc, uid):
            xml = (
                '<?xml version="1.0" encoding="UTF-8"?>'
                '<tv><channel id="test.de">'
                "<display-name>Test ARD</display-name></channel>"
                f'<programme start="{_fmt_xmltv_ts(start)}" '
                f'stop="{_fmt_xmltv_ts(stop)}" channel="test.de">'
                f'<title lang="de">{title}</title>'
                f'<desc lang="de">{desc}</desc>'
                f'<episode-num system="dd_progid">{uid}</episode-num>'
                "</programme></tv>"
            )
            self.tvh.send_xmltv(xml)

        push_with_uid(start_ts, stop_ts, "Original UID", "Orig Desc", "EP001")
        _, g = self.tvh.request_json(
            "GET", "/api/epg/events/grid?metadataLocked=0&lang=ger"
        )
        ev = next(e for e in g["entries"] if e["start"] == start_ts)
        eid = ev["eventId"]
        self.assertEqual(ev.get("eventId_xmltv"), "EP001")

        code, res = self.tvh.request_json(
            "POST",
            "/api/epg/events/enrich",
            {
                "lang": "de",
                "events": json.dumps(
                    [
                        {
                            "eventId": eid,
                            "title": "Enriched UID",
                            "image": "https://example.com/uid.jpg",
                        }
                    ]
                ),
            },
        )
        self.assertEqual(code, 200)
        self.assertEqual(res, {"updated": 1, "unchanged": 0, "notFound": 0})

        # Same unique ID, shifted start (+300s), same stop: start updates, lock & enrichment kept
        shifted_start = start_ts + 300
        push_with_uid(shifted_start, stop_ts, "Changed Raw Title", "Raw Desc", "EP001")
        _, g_shifted = self.tvh.request_json(
            "GET", f"/api/epg/events/load?eventId={eid}&lang=ger"
        )
        self.assertEqual(g_shifted["totalCount"], 1)
        ev_shifted = g_shifted["entries"][0]
        self.assertEqual(ev_shifted["start"], shifted_start)
        self.assertEqual(ev_shifted["stop"], stop_ts)
        self.assertEqual(ev_shifted["title"], "Enriched UID")
        self.assertEqual(ev_shifted["image"], "https://example.com/uid.jpg")
        self.assertEqual(ev_shifted.get("metadataLocked"), 1)

        # Different unique ID at the same slot: auto-unlock, clear stale enrichment, apply new title
        push_with_uid(shifted_start, stop_ts, "Replacement Show", "New Desc", "EP002")
        _, g_rep = self.tvh.request_json(
            "GET", "/api/epg/events/grid?lang=ger"
        )
        matches = [e for e in g_rep["entries"] if e["start"] == shifted_start]
        self.assertEqual(len(matches), 1, matches)
        ev_rep = matches[0]
        self.assertEqual(ev_rep.get("metadataLocked", 0), 0)
        self.assertEqual(ev_rep.get("eventId_xmltv"), "EP002")
        self.assertEqual(ev_rep["title"], "Replacement Show")
        self.assertNotIn("image", ev_rep)

    def test_reused_channel_resolves_to_parent(self):
        self.tvh.start(noacl=True, default_config=True)
        parent_uuid = self.tvh.setup_xmltv_channel()

        code, slave_ch = self.tvh.request_json(
            "POST",
            "/api/channel/create",
            {
                "conf": json.dumps(
                    {
                        "name": "Slave ARD",
                        "enabled": True,
                        "epg_parent": parent_uuid,
                    }
                )
            },
        )
        self.assertEqual(code, 200, slave_ch)
        slave_uuid = slave_ch["uuid"]

        now = int(time.time())
        start_ts = now + 7200
        stop_ts = start_ts + 3600
        self.tvh.push_programme(
            "test.de", start_ts, stop_ts, "Parent Raw", "Parent Desc", lang="de"
        )

        _, g = self.tvh.request_json("GET", "/api/epg/events/grid?lang=ger")
        parent_ev = next(
            e
            for e in g["entries"]
            if e["channelUuid"] == parent_uuid and e["start"] == start_ts
        )
        slave_ev = next(
            e
            for e in g["entries"]
            if e["channelUuid"] == slave_uuid and e["start"] == start_ts
        )
        self.assertNotEqual(parent_ev["eventId"], slave_ev["eventId"])

        code, res = self.tvh.request_json(
            "POST",
            "/api/epg/events/enrich",
            {
                "lang": "de",
                "events": json.dumps(
                    [
                        {
                            "eventId": slave_ev["eventId"],
                            "title": "Enriched Via Slave",
                            "image": "https://example.com/slave.jpg",
                        }
                    ]
                ),
            },
        )
        self.assertEqual(code, 200)
        self.assertEqual(res, {"updated": 1, "unchanged": 0, "notFound": 0})

        def check_both():
            _, g2 = self.tvh.request_json("GET", "/api/epg/events/grid?lang=ger")
            for ch_uuid in (parent_uuid, slave_uuid):
                ev = next(
                    e
                    for e in g2["entries"]
                    if e["channelUuid"] == ch_uuid and e["start"] == start_ts
                )
                self.assertEqual(ev["title"], "Enriched Via Slave")
                self.assertEqual(ev["image"], "https://example.com/slave.jpg")
                self.assertEqual(ev.get("metadataLocked"), 1)

        check_both()

        # Verify persistence across restart (epgdb.v3 only stores parent channels)
        self.tvh.stop()
        self.tvh.start(noacl=True, default_config=False)
        check_both()


def main():
    global TVH_BINARY
    parser = argparse.ArgumentParser(description="EPG enrichment integration tests")
    parser.add_argument(
        "--binary",
        default=DEFAULT_BINARY,
        help=f"Path to tvheadend binary (default: {DEFAULT_BINARY})",
    )
    args, remaining = parser.parse_known_args()
    TVH_BINARY = os.path.abspath(args.binary)
    unittest.main(argv=[sys.argv[0]] + remaining)


if __name__ == "__main__":
    main()
