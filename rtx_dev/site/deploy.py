"""Put site/ on dn.bnblab.io (the advanstage VPS, Caddy, beside bnblab.io).

    uv run --no-project --with markdown site/deploy.py [--dry-run]
    uv run --no-project --with markdown site/deploy.py --setup     # once: DNS record + Caddy block

The material editor's guide, /editor/, is made from raze/docs/editor.md, with the
landing page's header and footer. /styles.css and /assets/... references are stamped ?v=<md5> so a replaced
file is never served from a stale cache. Nothing on the server is deleted.
"""
import hashlib
import json
import os
import re
import shutil
import subprocess
import sys
import tempfile
import urllib.request

SITE = os.path.dirname(os.path.abspath(__file__))
HOST, WEB, DOMAIN, IP = "advanstage", "/var/www/dn", "dn.bnblab.io", "187.77.76.105"
CADDY = """
# dn.bnblab.io: the Raze RTX landing page (raze/rtx_dev/site, deploy.py).
dn.bnblab.io {
	root * /var/www/dn
	encode zstd gzip
	file_server
	header {
		Strict-Transport-Security "max-age=31536000"
		X-Content-Type-Options nosniff
		Referrer-Policy strict-origin-when-cross-origin
		-Server
	}
	@assets path /assets/* /fonts/* /*.css
	header @assets Cache-Control "public, max-age=604800"
}
"""


def ssh(cmd):
    return subprocess.run(["ssh", "-o", "BatchMode=yes", HOST, cmd], check=True, capture_output=True, text=True).stdout


def setup():
    # DNS: one A record beside doska/signalka; the zone's other records stay.
    token = json.load(open("C:/src/advantage_app/.mcp.json"))["mcpServers"]["hostinger-dns"]["env"]["HOSTINGER_API_TOKEN"]
    req = urllib.request.Request("https://developers.hostinger.com/api/dns/v1/zones/bnblab.io", method="PUT",
                                 data=json.dumps({"overwrite": False, "zone": [
                                     {"name": "dn", "type": "A", "ttl": 300, "records": [{"content": IP}]}]}).encode(),
                                 headers={"Authorization": f"Bearer {token}", "Content-Type": "application/json",
                                          "Accept": "application/json", "User-Agent": "bnblab-deploy"})
    urllib.request.urlopen(req).read()
    print("dns: dn A", IP)
    if DOMAIN + " {" in ssh("cat /etc/caddy/Caddyfile"):
        print("caddy: block already there")
        return
    ssh("cp /etc/caddy/Caddyfile /etc/caddy/Caddyfile.bak-dn && mkdir -p " + WEB)
    subprocess.run(["ssh", "-o", "BatchMode=yes", HOST, "tee -a /etc/caddy/Caddyfile >/dev/null"],
                   input=CADDY, text=True, check=True)
    ssh("caddy validate --config /etc/caddy/Caddyfile --adapter caddyfile && systemctl reload caddy")
    print("caddy: block added, validated, reloaded")


def md5(path):
    with open(path, "rb") as f:
        return hashlib.md5(f.read()).hexdigest()[:8]


def guide(landing, out):
    """/editor/: raze/docs/editor.md between the landing page's header and footer."""
    import markdown
    docs = os.path.join(os.path.dirname(SITE), "raze", "docs")
    with open(os.path.join(docs, "editor.md"), encoding="utf-8") as f:
        md = markdown.Markdown(extensions=["tables", "sane_lists", "toc"])
        body = md.convert(f.read())
    os.mkdir(os.path.join(out, "editor"))
    for name in set(re.findall(r'src="([^"/]+)"', body)):
        shutil.copy(os.path.join(docs, name), os.path.join(out, "editor", name))
    body = body.replace("<img ", '<img loading="lazy" ')
    sections = "".join(f'<a href="#{t["id"]}">{t["name"]}</a>' for t in md.toc_tokens[0]["children"])
    page, n = re.subn(r'(<div class="wrap toc-row">).*?(</div>)', lambda m: m[1] + sections + m[2], landing, flags=re.S)
    assert n == 1
    header, rest = page.split("</header>", 1)
    # the landing page's own section links lead back to it; this page's row stays
    top, row = header.split('<nav aria-label="Sections"', 1)
    top = top.replace('href="#top"', 'href="/"').replace('href="#', 'href="/#').replace('<use href="/#', '<use href="#')
    top, n = re.subn(r"<title>.*?</title>", "<title>Material editor guide · Raze RTX</title>", top)
    assert n == 1
    top = re.sub(r'(<meta (?:name="description"|property="og:description") content=")[^"]*', r"\1How to use the material editor in Raze RTX: "
                 "presets, reflection, light, relief and rain for any surface, edited while the game shows it.", top)
    top = re.sub(r'(<meta property="og:title" content=")[^"]*', r"\1Raze RTX: the material editor", top)
    top = re.sub(r'(<meta property="og:image" content=")[^"]*', rf"\1https://{DOMAIN}/editor/editor.webp", top)
    footer = re.search(r"<footer.*?</footer>", rest, re.S)[0]
    return f'{top}<nav aria-label="Sections"{row}</header>\n\n  <main class="wrap doc" id="top">\n{body}\n  </main>\n\n  {footer}\n</body>\n</html>\n'


def deploy(dry):
    out = tempfile.mkdtemp(prefix="dn-site-")
    shutil.copytree(SITE, out, dirs_exist_ok=True, ignore=shutil.ignore_patterns("deploy.py", "__pycache__"))
    html = open(os.path.join(SITE, "index.html"), encoding="utf-8").read()
    stamp = lambda m: (f'{m.group(1)}{m.group(2)}?v={md5(os.path.join(SITE, m.group(2).lstrip("/")))}{m.group(3)}'
                       if os.path.isfile(os.path.join(SITE, m.group(2).lstrip("/"))) else m.group(0))
    for rel, page in (("index.html", html), ("editor/index.html", guide(html, out))):
        page = re.sub(r'((?:src|href|poster)=")(/(?:[a-z]+\.css|assets/[^"?]+))(")', stamp, page)
        with open(os.path.join(out, rel), "w", encoding="utf-8", newline="\n") as f:
            f.write(page)
    print("built", out)
    if dry:
        return
    files = [os.path.relpath(os.path.join(d, n), out).replace("\\", "/") for d, _, ns in os.walk(out) for n in ns]
    ssh(f"mkdir -p {WEB}/assets {WEB}/fonts {WEB}/editor")
    # one connection: the server drops some when there is one for each file
    subprocess.run(["scp", "-q", "-r", "-o", "BatchMode=yes", *sorted(os.listdir(out)), f"{HOST}:{WEB}/"], cwd=out, check=True)
    ssh(f"chmod -R a+rX {WEB}")
    print(f"deployed {len(files)} files to {HOST}:{WEB}")


if __name__ == "__main__":
    setup() if "--setup" in sys.argv else deploy("--dry-run" in sys.argv)
