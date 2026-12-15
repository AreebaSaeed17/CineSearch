"""
CineSearch web server. It is only a thin bridge: every search and every autocomplete suggestion is answered
by the team's C++ programs, which Flask starts once and talks to over a pipe (one request line in, one JSON line out).

  search_bridge  (bridge/search_bridge.cpp)       barrels.h + ranking.h + semantic.h  -> /api/search, /api/add, /api/stats, /api/debug
  autocomplete   (autocomplete/autocomplete.cpp)  lexicon + forward index + docs      -> /api/autocomplete

Build (from the repo root):
  g++ -O2 -std=c++17 bridge/search_bridge.cpp -o search_bridge
  g++ -O2 -std=c++17 autocomplete/autocomplete.cpp -o autocomplete
Run:
  python app.py          (CINE_DATA=/folder/with/generated/files if they are not in the repo root or ./data)
"""
import json, os, subprocess, sys, threading
from flask import Flask, jsonify, request, send_from_directory

HERE = os.path.dirname(os.path.abspath(__file__))
EXE = ".exe" if os.name == "nt" else ""
DATA_DIR = os.path.abspath(os.environ.get("CINE_DATA") or os.path.join(HERE, "..", "output"))


class Program:
    """A long-running C++ program that answers one JSON line per request line."""
    def __init__(self, name, env_var, *args):
        exe = os.environ.get(env_var) or os.path.join(HERE, name + EXE)
        if not os.path.isfile(exe):
            sys.exit(f"Cannot find '{exe}'. Compile it first (see the top of app.py).")
        self.lock = threading.Lock()
        self.p = subprocess.Popen([exe, *args], stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                                  text=True, encoding="utf-8", bufsize=1)
        if self.p.stdout.readline().strip() != "READY":            # the program prints READY once its data is loaded
            sys.exit(f"{name} failed to start (see the message above).")

    def ask(self, line):
        line = line.replace("\r", " ").replace("\n", " ")
        with self.lock:
            self.p.stdin.write(line + "\n")
            self.p.stdin.flush()
            reply = self.p.stdout.readline()
        try:
            return json.loads(reply)
        except ValueError:
            return {"error": "bad reply from the C++ program: " + reply[:200]}


search_bridge = Program("search_bridge", "CINE_SEARCH", DATA_DIR)
autocomplete = Program("autocomplete", "CINE_AUTOCOMPLETE", DATA_DIR)
print("Data folder:", DATA_DIR)
_stats = search_bridge.ask("stats")
if _stats.get("dataMessage"):
    print("\n*** WARNING:", _stats["dataMessage"], "\n")

app = Flask(__name__, static_folder=HERE)

@app.get("/")
def index():
    return send_from_directory(HERE, "index.html")


@app.get("/api/search")
def api_search():
    q = request.args.get("q", "").strip().replace("\t", " ")
    if not q:
        return jsonify(error="Missing query parameter 'q'"), 400
    page = max(1, request.args.get("page", 1, type=int))
    per_page = min(50, max(1, request.args.get("per_page", 10, type=int)))
    kind = request.args.get("type", "all")
    if kind not in ("all", "question", "answer"):
        return jsonify(error="type must be all, question or answer"), 400
    semantic = "1" if request.args.get("sem", "1") == "1" else "0"
    return jsonify(search_bridge.ask(f"search\t{q}\t{page}\t{per_page}\t{kind}\t{semantic}"))


@app.get("/api/autocomplete")
def api_autocomplete():
    text = "".join(c for c in request.args.get("q", "") if c >= " ")      # no control characters (\x01 is the reload command)
    return jsonify(suggestions=autocomplete.ask(text).get("suggestions", []))

@app.post("/api/add")
def api_add():
    """Dynamic content addition: {title, body, tags, type: "question" | "answer", parentId?: int}"""
    data = request.get_json(silent=True) or {}
    clean = lambda value, limit: " ".join(str(value or "").split())[:limit]
    title, body, tags = clean(data.get("title"), 300), clean(data.get("body"), 20000), clean(data.get("tags"), 200)
    kind = "answer" if str(data.get("type", "")).lower() == "answer" else "question"
    raw_parent = str(data.get("parentId") or "0").strip()
    parent_id = raw_parent if raw_parent.isdigit() else "0"

    if not title and kind == "question":
        return jsonify(ok=False, error="Title is required."), 400
    if not body:
        return jsonify(ok=False, error="Body is required."), 400

    reply = search_bridge.ask(f"add\t{title}\t{body}\t{tags}\t{kind}\t{parent_id}")
    if not reply.get("ok"):
        return jsonify(reply), 400
    threading.Thread(target=lambda: autocomplete.ask("\x01reload"), daemon=True).start()
    return jsonify(reply)

import tempfile

@app.post("/api/add_file")
def api_add_file():
    """Dynamic content addition from uploaded .json or .txt file"""
    f = request.files.get("file")
    if not f or not f.filename:
        return jsonify(ok=False, error="Please select a .json or .txt file."), 400
    ext = os.path.splitext(f.filename)[1].lower()
    if ext not in (".json", ".txt"):
        return jsonify(ok=False, error="Only .json or .txt files are supported."), 400
    fmt = "json" if ext == ".json" else "txt"
    with tempfile.NamedTemporaryFile(delete=False, suffix=ext) as tmp:
        f.save(tmp.name)
        tmp_path = tmp.name
    try:
        reply = search_bridge.ask(f"addfile\t{fmt}\t{tmp_path}")
    finally:
        if os.path.exists(tmp_path):
            os.remove(tmp_path)
    if not reply.get("ok"):
        return jsonify(reply), 400
    threading.Thread(target=lambda: autocomplete.ask("\x01reload"), daemon=True).start()
    return jsonify(reply)


@app.post("/api/edit")
def api_edit():
    """Edit a UI-added document: {id, title, body, tags, type}"""
    data = request.get_json(silent=True) or {}
    clean = lambda value, limit: " ".join(str(value or "").split())[:limit]
    doc_id = str(data.get("id", "")).strip()
    title, body, tags = clean(data.get("title"), 300), clean(data.get("body"), 20000), clean(data.get("tags"), 200)
    kind = "answer" if str(data.get("type", "")).lower() == "answer" else "question"
    if not doc_id.isdigit():
        return jsonify(ok=False, error="Valid document id is required."), 400
    if not title or not body:
        return jsonify(ok=False, error="Title and body are required."), 400
    reply = search_bridge.ask(f"edit\t{doc_id}\t{title}\t{body}\t{tags}\t{kind}")
    if not reply.get("ok"):
        return jsonify(reply), 400
    threading.Thread(target=lambda: autocomplete.ask("\x01reload"), daemon=True).start()
    return jsonify(reply)

@app.post("/api/delete")
def api_delete():
    """Delete a UI-added document: {id}"""
    data = request.get_json(silent=True) or {}
    doc_id = str(data.get("id", "")).strip()
    if not doc_id.isdigit():
        return jsonify(ok=False, error="Valid document id is required."), 400
    reply = search_bridge.ask(f"delete\t{doc_id}")
    if not reply.get("ok"):
        return jsonify(reply), 400
    return jsonify(reply)

@app.get("/api/debug")
def api_debug():
    """What the engine knows about one word, e.g. /api/debug?w=katniss"""
    return jsonify(search_bridge.ask("debug\t" + request.args.get("w", "").strip().lower().replace("\t", " ")))


@app.get("/api/stats")
def api_stats():
    return jsonify(search_bridge.ask("stats"))


if __name__ == "__main__":
    app.run(debug=False, port=int(os.environ.get("PORT", 5000)))
