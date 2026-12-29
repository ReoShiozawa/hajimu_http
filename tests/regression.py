from pathlib import Path
import subprocess
import sys
import os
import threading
import time
import gzip
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
import tempfile

binary = Path(sys.argv[1]).resolve()
root = Path(__file__).resolve().parents[1]
plugin = (root / "hajimu_http.hjp").as_posix()


def run(code, expected):
    with tempfile.TemporaryDirectory(dir=root, prefix="http test ") as tmp:
        script = Path(tmp) / "run.jp"
        if "UPLOAD_PATH" in code:
            folder = Path(tmp) / "測定 資料"
            folder.mkdir()
            upload_path = folder / "試料 01.bin"
            code = code.replace("UPLOAD_PATH", upload_path.as_posix())
        script.write_text(f'取り込む "{plugin}" として P\n' + code, encoding="utf-8")
        r = subprocess.run([binary.as_posix(), script.as_posix()], cwd=tmp, capture_output=True,
                           encoding="utf-8", timeout=30, env={**os.environ, "no_proxy": "*", "NO_PROXY": "*"})
        assert not list(Path(tmp).rglob(".hjp-*"))
        if "試料 01.bin" in code:
            assert upload_path.read_bytes() == blob, r
        if "target.bin" in code:
            assert (Path(tmp) / "target.bin").read_bytes() == blob, r
        if "fresh.bin" in code:
            assert (Path(tmp) / "fresh.bin").read_bytes() == bytes(range(5)), r
            assert not (Path(tmp) / "failed.bin").exists()
        lines = r.stdout.splitlines()
        assert not r.returncode and len(lines) == len(expected), (r, expected)
        for i, (actual, wanted) in enumerate(zip(lines, expected)):
            assert (bool(actual) if wanted is None else actual == wanted), (i, actual, wanted, r)

blob = bytes(range(256)) * 600


class Handler(BaseHTTPRequestHandler):
    def log_message(self, *args):
        pass

    def do_GET(self):
        path = self.path
        status = 200
        h = {}
        data = b"ok"
        auth = self.headers.get("Authorization", "")
        if path == "/cookie":
            h["Set-Cookie"] = "id=123; Path=/; HttpOnly"
        elif path == "/check":
            data = self.headers.get("Cookie", "absent").encode()
        elif path == "/auth":
            data = auth.encode()
        elif path == "/key":
            data = self.headers.get("X-Key", "absent").encode()
        elif path == "/digest":
            if auth.startswith("Digest ") and 'username="abc"' in auth:
                data = b"challenge answered"
            else:
                status = 401
                h["WWW-Authenticate"] = 'Digest realm="test", nonce="123", qop="auth"'
        elif path == "/retry":
            self.server.count += 1
            if self.server.count < 3:
                status = 503
                h["Retry-After"] = "0"
        elif path == "/redirect":
            status = 302
            h["Location"] = "/"
        elif path == "/blob":
            data = blob
        elif path == "/tiny":
            data = bytes(range(5))
        elif path == "/compressed":
            h["Content-Encoding"] = "gzip"
            data = gzip.compress(b"abc" * 1024)
        elif path == "/missing":
            status = 404
        elif path == "/slow":
            time.sleep(0.25)
        self.send_response(status)
        self.send_header("Content-Length", str(len(data) + (path == "/partial")))
        self.send_header("X-Check", "value")
        if path == "/multiple":
            self.send_header("X-Tag", "first")
            self.send_header("x-tag", "second")
        elif path == "/many":
            for i in range(1025):
                self.send_header("X-Item", str(i))
        for key, value in h.items():
            self.send_header(key, value)
        self.end_headers()
        try:
            self.wfile.write(data)
        except OSError:
            pass

    def do_POST(self):
        data = self.rfile.read(int(self.headers["Content-Length"]))
        if self.path == "/multipart":
            valid = (self.headers.get_content_type() == "multipart/form-data"
                     and b'filename="target.bin"' in data and blob in data
                     and b'name="title"' in data and b"example" in data)
            data = b"multipart-ok" if valid else b"invalid"
        elif self.path == "/unicode":
            filename = 'filename="試料 01.bin"'.encode("utf-8")
            valid = (data.count(filename) == 2 and data.count(blob) == 2
                     and "測定 資料".encode("utf-8") not in data)
            data = b"unicode-ok" if valid else b"invalid"
        self.send_response(503 if self.path == "/retry" else 201)
        self.end_headers()
        self.wfile.write(b"uploaded" if data == blob else data)

    do_PUT = do_POST
    do_PATCH = do_POST


with ThreadingHTTPServer(("127.0.0.1", 0), Handler) as server:
    server.count = 0
    threading.Thread(target=server.serve_forever, daemon=True).start()
    url = f"http://127.0.0.1:{server.server_port}"
    docs = (root / "README.md").read_text(encoding="utf-8").split("```jp\n")
    sample = docs[1].split("```")[0].split("\n", 1)[1].replace('H[', 'P[')
    loop = docs[2].split("```")[0].replace('H[', 'P[')
    run(sample.replace("http://127.0.0.1:8000", url), ["ok"])
    run('変数 s = P["session"]()\n' + loop.replace("http://127.0.0.1:8000/data", url + "/tiny"), ["5"])
    example = (root / "examples/quickstart.jp").read_text(encoding="utf-8")
    run(example.split("\n", 1)[1].replace("http://127.0.0.1:8000", url), ["200", "ok"])
    run(example.split("\n", 1)[1].replace("http://127.0.0.1:8000", url + "/partial").replace("/partial/", "/partial"), ["null", None])
    prefix = f'変数 s = P["セッション"]()\n変数 u = "{url}"\n'
    run(prefix + '''
表示(P["取得"](s,u+"/cookie"))
表示(P["ヘッダ"](s,"x-check"))
変数 jar = P["cookies"](s)
P["get"](s,u+"/check")
表示(P["本文"](s))
P["clear_cookies"](s)
P["get"](s,u+"/check")
表示(P["body"](s))
表示(P["add_cookie"](s,jar[0]))
P["get"](s,u+"/check")
表示(P["body"](s))
P["認証"](s,"basic","abc","def")
P["get"](s,u+"/auth")
表示(P["body"](s))
P["auth"](s,"digest","abc","def")
表示(P["get"](s,u+"/digest"))
表示(P["body"](s))
P["auth"](s,"bearer","","tok")
P["get"](s,u+"/auth")
表示(P["body"](s))
P["auth"](s,"key","X-Key","123")
P["get"](s,u+"/key")
表示(P["body"](s))
P["auth"](s,"none","","")
表示(P["get"](s,u+"/redirect"))
P["follow"](s,真)
表示(P["get"](s,u+"/redirect"))
表示(P["effective_url"](s))
P["再試行"](s,2,1)
表示(P["get"](s,u+"/retry"))
表示(P["attempts"](s))
表示(P["post"](s,u+"/retry","once"))
表示(P["試行回数"](s))
表示(P["body"](s))
表示(P["フォーム"]([["a","a b"],["a",2]]))
表示(P["要求"](s,"PATCH",u,[0,128,255]))
表示(P["bytes"](s))
表示(P["body"](s))
表示(P["エラー"]())
表示(P["閉じる"](s))
表示(P["close"](s))
''', ["200","value","id=123","absent","真","id=123","Basic YWJjOmRlZg==","200",
      "challenge answered","Bearer tok","123","302","200",url+"/","200","3","503",
      "1","once","a=a%20b&a=2","201","[0, 128, 255]","null",None,"真","null"])
    run(prefix + '''
表示(P["download"](s,u+"/blob","target.bin"))
表示(P["size"](s))
表示(P["アップロード"](s,u,"target.bin"))
表示(P["body"](s))
表示(P["複合送信"](s,u+"/multipart",[["title","example"],["file","target.bin","application/octet-stream"]]))
表示(P["body"](s))
表示(P["download"](s,u+"/missing","target.bin"))
表示(P["download"](s,u+"/partial","target.bin"))
表示(P["last_error"]())
表示(P["stream_open"](s,u+"/tiny"))
表示(P["stream_read"](s,2))
表示(P["ストリーム読取"](s,20))
表示(P["stream_read"](s,2))
表示(P["状態"](s))
表示(P["ストリーム開始"](s,u+"/blob"))
表示(P["stream_read"](s,4))
表示(P["get"](s,u))
表示(P["stream_cancel"](s))
表示(P["limit"](s,1))
表示(P["ダウンロード"](s,u,"target.bin"))
表示(P["エラー"]())
表示(P["close"](s))
''', ["200",str(len(blob)),"201","uploaded","201","multipart-ok","404","null",None,"真","[0, 1]",
      "[2, 3, 4]","[]","200","真","[0, 1, 2, 3]","null","真","真","null",None,"真"])
    for expr in ['"get"](s,"file:///tmp")','"timeout"](s,0,10)','"retry"](s,7,0)',
                 '"set_header"](s,"Host","other")','"post"](s,u,[256])',
                 '"stream_read"](s,0)','"auth"](s,"bad","","")']:
        run(prefix + f'表示(P[{expr})\n表示(P["エラー"]())', ["null", None])
    run(prefix + '''
P["stream_open"](s,u+"/blob")
変数 chunk = P["stream_read"](s,8191)
変数 total = 0
while 長さ(chunk) > 0:
    total = total + 長さ(chunk)
    chunk = P["stream_read"](s,8191)
end
表示(total)
表示(P["status"](s))
表示(P["size"](s))
表示(P["get"](s,u))
''', [str(len(blob)), "200", str(len(blob)), "200"])
    run(prefix + '''
表示(P["タイムアウト"](s,100,40))
表示(P["get"](s,u+"/slow"))
表示(P["エラー"]())
表示(P["timeout"](s,1000,5000))
表示(P["ヘッダ設定"](s,"X-Key","custom"))
表示(P["get"](s,u+"/key"))
表示(P["body"](s))
P["転送追従"](s,真)
表示(P["get"](s,u+"/redirect"))
表示(P["last_error"]())
P["set_header"](s,"x-key","")
表示(P["get"](s,u+"/redirect"))
P["get"](s,u+"/cookie")
変数 other = P["session"]()
P["get"](other,u+"/check")
表示(P["body"](other))
表示(P["close"](other))
表示(P["close"](s))
''', ["真","null",None,"真","真","200","custom","null",None,"200","absent","真","真"])
    run(prefix + '''
表示(P["get"](s,u+"/multiple"))
表示(P["ヘッダ値一覧"](s,"X-TAG"))
表示(P["header_values"](s,"absent"))
表示(P["header"](s,"x-tag"))
表示(P["post"](s,u,[256]))
表示(P["status"](s))
表示(P["attempts"](s))
表示(P["get"](s,u+"/many"))
表示(P["last_error"]())
表示(P["get"](s,u))
表示(P["body"](s))
''', ["200","[first, second]","[]","second","null","null","0","null",None,"200","ok"])
    run(prefix + '''
表示(P["新規ダウンロード"](s,u+"/tiny","fresh.bin"))
表示(P["download_new"](s,u,"fresh.bin"))
表示(P["エラー"]())
表示(P["状態"](s))
表示(P["download"](s,u,"."))
表示(P["status"](s))
表示(P["download_new"](s,u+"/missing","failed.bin"))
表示(P["download_new"](s,u+"/partial","failed.bin"))
表示(P["upload"](s,u,"."))
表示(P["limit"](s,3071))
表示(P["download"](s,u+"/compressed","failed.bin"))
表示(P["limit"](s,3072))
表示(P["get"](s,u+"/compressed"))
表示(P["size"](s))
''', ["200","null",None,"null","null","null","404","null","null","真","null","真","200","3072"])
    run(prefix + '''
P["stream_open"](s,u+"/tiny")
表示(P["stream_read"](s,1))
表示(P["get"](s,u))
表示(P["stream_read"](s,5))
表示(P["stream_read"](s,5))
表示(P["get"](s,u))
''', ["[0]","null","[1, 2, 3, 4]","[]","200"])
    run(prefix + '''
変数 path = "UPLOAD_PATH"
表示(P["新規ダウンロード"](s,u+"/blob",path))
表示(P["upload"](s,u,path))
表示(P["本文"](s))
表示(P["multipart"](s,u+"/unicode",[["a",path,"application/octet-stream"],["b",path,"application/octet-stream"]]))
表示(P["body"](s))
表示(P["複合送信"](s,u,[["a",path,"application/octet-stream"],["b","missing.bin","text/plain"]]))
表示(P["ダウンロード"](s,u+"/blob",path))
表示(P["アップロード"](s,u,"測定 資料/試料 01.bin"))
表示(P["body"](s))
表示(P["close"](s))
''', ["200","201","uploaded","201","unicode-ok","null","200","201","uploaded","真"])
    server.shutdown()
print("PASS loopback HTTP, auth, cookies, retries, streams and atomic file transfer")
