"""
CineSearch web server. It is only a thin bridge: every search and every autocomplete suggestion is answered
by the team's C++ programs, which Flask starts once and talks to over a pipe (one request line in, one JSON line out).

  search_bridge  (bridge/search_bridge.cpp)       barrels.h + ranking.h + semantic.h  -> /api/search, /api/stats, /api/debug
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
    text = request.args.get("q", "")
    return jsonify(suggestions=autocomplete.ask(text)["suggestions"])


@app.get("/api/debug")
def api_debug():
    """What the engine knows about one word, e.g. /api/debug?w=katniss"""
    return jsonify(search_bridge.ask("debug\t" + request.args.get("w", "").strip().lower().replace("\t", " ")))


@app.get("/api/stats")
def api_stats():
    return jsonify(search_bridge.ask("stats"))


if __name__ == "__main__":
    app.run(debug=False, port=int(os.environ.get("PORT", 5000)))
