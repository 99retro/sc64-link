#!/usr/bin/env python3
"""Serve the web interface from firmware/web/ while working on it, without flashing.

    dev_server.py                      # API calls go to the Link (SC64_LINK_HOST, default sc64link.local)
    dev_server.py --storage DIR        # ...except files: DIR stands in for the console's SD card,
                                       #    so the file manager can be tried with no console in its menu
    dev_server.py --demo FILE          # JSON merged over the Link's answers, for screenshots:
                                       #    {"status": {...}, "achievements": [...]}

Open http://localhost:8064/.
"""
import argparse
import base64
import json
import os
import shutil
import urllib.error
import urllib.parse
import urllib.request
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

HERE = os.path.dirname(os.path.abspath(__file__))
WEB = os.path.join(HERE, "..", "firmware", "web", "index.html")
BRAND = os.path.join(HERE, "..", "brand")
LINK = "http://" + os.environ.get("SC64_LINK_HOST", "sc64link.local")
args = None
demo = {}


def merge(into, extra):
    for key, value in extra.items():
        if isinstance(value, dict) and isinstance(into.get(key), dict):
            merge(into[key], value)
        else:
            into[key] = value


def page() -> bytes:
    html = open(WEB, encoding="utf-8").read()
    logo = open(os.path.join(BRAND, "logo.svg"), encoding="utf-8").read()
    icon = open(os.path.join(BRAND, "icon.svg"), encoding="utf-8").read()
    html = html.replace("<!--LOGO-->", logo[logo.index("<svg"):])
    lang = os.path.join(os.path.dirname(WEB), "lang")      # same order as firmware/scripts/embed_ui.py
    texts = {code: json.load(open(os.path.join(lang, code + ".json"), encoding="utf-8")) for code in "en pt es fr de it ja zh".split()}
    html = html.replace("/*LANG*/{}/*LANG*/", json.dumps(texts, ensure_ascii=False))
    return html.replace("data:ICON", "data:image/svg+xml;base64," + base64.b64encode(icon.encode()).decode()).encode()


class Handler(BaseHTTPRequestHandler):
    def log_message(self, *_):
        pass

    def reply(self, code, body, kind="application/json; charset=utf-8", extra=()):
        if isinstance(body, (dict, list)):
            body = json.dumps(body).encode()
        self.send_response(code)
        self.send_header("Content-Type", kind)
        self.send_header("Content-Length", str(len(body)))
        for name, value in extra:
            self.send_header(name, value)
        self.end_headers()
        self.wfile.write(body)

    def local(self, query):
        path = query.get("path", [""])[0]
        if not path.startswith("/") or ".." in path:
            return None
        return os.path.join(args.storage, path.lstrip("/"))

    def proxy(self, body=None):
        request = urllib.request.Request(LINK + self.path, data=body, method=self.command)
        if "Content-Type" in self.headers:
            request.add_header("Content-Type", self.headers["Content-Type"])
        try:
            with urllib.request.urlopen(request, timeout=30) as response:
                data = response.read()
                if self.path.startswith("/api/status") and not self.path.endswith(".txt") and (args.storage or demo):
                    status = json.loads(data)
                    if args.storage:                          # pretend the console sits in its menu
                        status["console"].update(title="N64FlashcartMenu", menu=True, revision=4)
                    merge(status, demo.get("status", {}))
                    data = json.dumps(status).encode()
                if self.path.startswith("/api/achievements") and "achievements" in demo:
                    data = json.dumps(demo["achievements"]).encode()
                self.reply(response.status, data, response.headers.get("Content-Type", "application/octet-stream"))
        except urllib.error.HTTPError as error:
            self.reply(error.code, error.read(), error.headers.get("Content-Type", "text/plain"))
        except OSError as error:
            self.reply(502, {"error": str(error)})

    def do_GET(self):
        url = urllib.parse.urlparse(self.path)
        query = urllib.parse.parse_qs(url.query)
        if url.path == "/":
            return self.reply(200, page(), "text/html; charset=utf-8")
        if args.storage and url.path == "/api/fs":
            target = self.local(query)
            if not target or not os.path.isdir(target):
                return self.reply(409, {"error": "No such directory"})
            entries = [{"n": name, "d": os.path.isdir(os.path.join(target, name)),
                        "s": 0 if os.path.isdir(os.path.join(target, name)) else os.path.getsize(os.path.join(target, name))}
                       for name in os.listdir(target)]
            return self.reply(200, {"path": query["path"][0], "entries": entries})
        if args.storage and url.path == "/api/fs/file":
            target = self.local(query)
            if not target or not os.path.isfile(target):
                return self.reply(409, {"error": "Could not open the file"})
            data = open(target, "rb").read()
            offset = int(query.get("offset", ["0"])[0])
            part = data[offset:offset + int(query["length"][0])] if "length" in query else data[offset:]
            kind = "image/png" if target.lower().endswith(".png") else "text/plain; charset=utf-8" if target.endswith((".ini", ".txt")) else "application/octet-stream"
            return self.reply(200, part, kind, [("X-File-Size", str(len(data)))])
        self.proxy()

    def do_POST(self):
        url = urllib.parse.urlparse(self.path)
        query = urllib.parse.parse_qs(url.query)
        body = self.rfile.read(int(self.headers.get("Content-Length", 0)))
        if args.storage and url.path == "/api/fs":
            target, op = self.local(query), query.get("op", [""])[0]
            try:
                if op == "rm":
                    os.rmdir(target) if os.path.isdir(target) else os.remove(target)
                elif op == "mkdir":
                    os.makedirs(target, exist_ok=True)
                elif op == "mv":
                    os.rename(target, os.path.join(args.storage, query["to"][0].lstrip("/")))
                else:
                    return self.reply(400, b"bad op", "text/plain")
            except OSError as error:
                return self.reply(409, {"error": str(error)})
            return self.reply(200, {"ok": True})
        if args.storage and url.path == "/api/fs/file":
            target = self.local(query)
            boundary = self.headers["Content-Type"].split("boundary=")[1].encode()
            part = body.split(b"--" + boundary)[1]
            data = part[part.index(b"\r\n\r\n") + 4:-2]
            os.makedirs(os.path.dirname(target), exist_ok=True)
            open(target, "wb").write(data)
            return self.reply(200, {"ok": True, "bytes": len(data)})
        if args.storage and url.path == "/api/menu":
            return self.reply(200, {"ok": True})
        self.proxy(body)

    do_DELETE = do_POST


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--storage", help="directory standing in for the console's SD card")
    parser.add_argument("--demo", help="JSON file merged over the Link's answers")
    parser.add_argument("--port", type=int, default=8064)
    args = parser.parse_args()
    if args.demo:
        demo = json.load(open(args.demo))
    print(f"http://localhost:{args.port}/  ->  {LINK}" + (f", files from {args.storage}" if args.storage else ""))
    ThreadingHTTPServer(("", args.port), Handler).serve_forever()
