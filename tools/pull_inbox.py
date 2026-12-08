#!/usr/bin/env python3
"""把私有收件仓库 inbox/ 下的贡献包拉到本地，供 ingest.py 使用。

用法：
  GH_TOKEN=... python3 tools/pull_inbox.py --repo owner/name --out inbox
"""
import argparse, base64, json, os, sys, urllib.request

API = "https://api.github.com"

def gh(path, token):
    req = urllib.request.Request(
        API + path,
        headers={
            "authorization": f"Bearer {token}",
            "accept": "application/vnd.github+json",
            "user-agent": "jmnext-pull-inbox",
        },
    )
    with urllib.request.urlopen(req, timeout=60) as r:
        return json.load(r)

def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--repo", required=True, help="owner/name")
    ap.add_argument("--out", default="inbox")
    ap.add_argument("--token", default=os.environ.get("GH_TOKEN", ""))
    a = ap.parse_args()
    if not a.token:
        sys.exit("缺少 GH_TOKEN")

    os.makedirs(a.out, exist_ok=True)
    tree = gh(f"/repos/{a.repo}/git/trees/main?recursive=1", a.token)
    packs = [x for x in tree.get("tree", []) if x["path"].startswith("inbox/") and x["path"].endswith(".jsonl.gz")]
    print(f"发现 {len(packs)} 个包")
    for item in packs:
        dest = os.path.join(a.out, os.path.basename(item["path"]))
        if os.path.exists(dest):
            continue
        blob = gh(f"/repos/{a.repo}/git/blobs/{item['sha']}", a.token)
        data = base64.b64decode(blob["content"])
        with open(dest, "wb") as f:
            f.write(data)
        print("saved", dest, len(data), "B")

if __name__ == "__main__":
    main()
