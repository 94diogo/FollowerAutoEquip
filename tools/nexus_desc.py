"""Update only the description of the MCM Auto Translator Nexus page (API v3), for a page that already has files.

The description is read from the file given with --desc (default: nexus/description-padrao.bbcode).
Files and summary are not touched.

The API key comes from the user environment variable NEXUS_API_KEY. Without --go it only prints what it would do.

    python tools/nexus_desc.py                  # dry run
    python tools/nexus_desc.py --go             # send
"""
import json, os, sys, urllib.error, urllib.request

API = "https://api.nexusmods.com/v3"
GAME = "skyrimspecialedition"
MOD = "200247"
UA = "FAE-desc/1.0"
ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))


def call(method, path, key, body=None):
    headers = {"Accept": "application/json", "User-Agent": UA, "apikey": key}
    data = None
    if body is not None:
        data = json.dumps(body).encode()
        headers["Content-Type"] = "application/json"
    req = urllib.request.Request(API + path, data=data, headers=headers, method=method)
    try:
        with urllib.request.urlopen(req, timeout=60) as r:
            raw = r.read()
            return json.loads(raw) if raw else {}
    except urllib.error.HTTPError as e:
        sys.exit(f"{method} {path}: HTTP {e.code}\n{e.read().decode(errors='replace')[:2000]}")


def main():
    go = "--go" in sys.argv
    path = os.path.join(ROOT, "nexus", "description-padrao.bbcode")
    if "--desc" in sys.argv:
        path = sys.argv[sys.argv.index("--desc") + 1]
    key = os.environ.get("NEXUS_API_KEY", "")
    if not key:
        sys.exit("NEXUS_API_KEY is not set")
    desc = open(path, encoding="utf-8").read().strip()
    mod = call("GET", f"/games/{GAME}/mods/{MOD}", key)["data"]
    print(f"mod: {mod.get('name')} (id {mod['id']})")
    print(f"description: {os.path.relpath(path, ROOT)} ({len(desc)} chars)")
    if not go:
        print("dry run: nothing sent. Add --go to send.")
        return
    call("PATCH", f"/mods/{mod['id']}", key, {"description": desc})
    print("description set")


if __name__ == "__main__":
    main()
