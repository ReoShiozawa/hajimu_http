from pathlib import Path
import subprocess
import sys
import os
import threading
import time
import gzip
import re
import shutil
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
import tempfile

binary = Path(sys.argv[1]).resolve()
root = Path(__file__).resolve().parents[1]
plugin = (root / "hajimu_http.hjp").as_posix()


def run(code, expected, files=None):
    with tempfile.TemporaryDirectory(dir=root, prefix="http test ") as tmp:
        script = Path(tmp) / "run.jp"
        if "UPLOAD_PATH" in code:
            folder = Path(tmp) / "測定 資料"
            folder.mkdir()
            upload_path = folder / "試料 01.bin"
            code = code.replace("UPLOAD_PATH", upload_path.as_posix())
        if code.startswith("取り込む "):
            shutil.copyfile(plugin, Path(tmp) / Path(plugin).name)
        else:
            code = f'取り込む "{plugin}" として P\n' + code
        script.write_text(code, encoding="utf-8")
        r = subprocess.run([binary.as_posix(), script.as_posix()], cwd=tmp, capture_output=True,
                           encoding="utf-8", timeout=30, env={**os.environ, "no_proxy": "*", "NO_PROXY": "*"})
        assert not list(Path(tmp).rglob(".hjp-*"))
        if "blocked.bin" in code:
            assert not (Path(tmp) / "blocked.bin").exists()
        for name, content in (files or {}).items():
            assert (Path(tmp) / name).read_bytes() == content, r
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
large = bytes(range(256)) * 4097
etag = 'W/"rev-1"'
stamp = "Wed, 21 Oct 2015 07:28:00 GMT"


class Handler(BaseHTTPRequestHandler):
    def log_message(self, *args):
        pass

    def log_request(self, code="-", size="-"):
        self.server.requests.append((self.command, self.path))

    def do_HEAD(self):
        self.send_response(200)
        self.send_header("Content-Length", "0")
        self.end_headers()

    def do_GET(self):
        path = self.path
        status = 200
        h = {}
        data = b"ok"
        auth = self.headers.get("Authorization", "")
        if path.startswith("/segments/"):
            tag = '"data-v1"'
            h["ETag"] = tag
            match = re.fullmatch(r"bytes=(\d+)-(\d*)", self.headers.get("Range", ""))
            validator = self.headers.get("If-Range")
            if not match or self.headers.get_all("Accept-Encoding") != ["identity"]:
                status = 400
            elif not match[2] and validator != tag:
                status = 412
            elif path in ("/segments/full", "/segments/truncated", "/segments/no-length"):
                h["ETag"] = '"data-v2"'
                data = b"replacement"
            else:
                start = int(match[1])
                end = min(int(match[2] or len(blob)), len(blob)-1)
                if start >= len(blob):
                    status, data = 416, b""
                    h["Content-Range"] = f"bytes */{len(blob)}"
                else:
                    status, data = 206, blob[start:end+1]
                    h["Content-Range"] = f"bytes {start}-{end}/{len(blob)}"
                    if path == "/segments/offset":
                        h["Content-Range"] = f"bytes {start+1}-{end+1}/{len(blob)+1}"
                    elif path == "/segments/short":
                        data = data[:-1]
                    elif path == "/segments/extra":
                        data += b"x"
                    elif path == "/segments/stale":
                        h["ETag"] = '"data-v2"'
                    elif path == "/segments/no-tag":
                        del h["ETag"]
                    elif path == "/segments/encoded":
                        h["Content-Encoding"] = "gzip"
                    elif path == "/segments/bad":
                        h["Content-Range"] = "bytes 1-3/*"
                    elif path == "/segments/overflow":
                        h["Content-Range"] = "bytes 777-153599/9007199254740992"
                    elif path == "/segments/multipart":
                        h["Content-Type"] = "multipart/byteranges; boundary=invalid"
                    elif path == "/segments/retry":
                        self.server.range_attempts += 1
                        if self.server.range_attempts == 1:
                            status, data, h = 503, b"retry", {}
        elif path == "/cookie":
            h["Set-Cookie"] = "id=123; Path=/; HttpOnly"
        elif path == "/check":
            data = self.headers.get("Cookie", "absent").encode()
        elif path in ("/cache", "/cache-retry", "/cache?lang=ja&q=a%20b"):
            tags = self.headers.get_all("If-None-Match", [])
            dates = self.headers.get_all("If-Modified-Since", [])
            h.update({"ETag": etag, "Last-Modified": stamp})
            data = b"cached"
            if path == "/cache-retry":
                self.server.rechecks += 1
                if self.server.rechecks == 1:
                    status = 503
            if (tags, dates) in [([etag], [stamp]), ([etag], []), ([], [stamp])]:
                if status == 200:
                    status, data = 304, b""
                    del h["Last-Modified"]
            elif tags or dates:
                status = 400
        elif path == "/conditions":
            data = (self.headers.get("If-None-Match", "") + "|" +
                    self.headers.get("If-Modified-Since", "")).encode()
        elif path == "/revision":
            h["ETag"] = self.server.revision
            if self.headers.get("If-None-Match") == self.server.revision:
                status, data = 304, b""
            elif self.server.revision == etag:
                self.server.revision = '"rev-2"'
                data = b"old"
            else:
                data = blob
        elif path == "/empty":
            status, data = 204, b""
        elif path == "/range":
            status, data = 206, b"xy"
            h["Content-Range"] = "bytes 0-1/10"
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
        elif path in ("/binary", "/large"):
            h["Content-Type"] = 'Application/Octet-Stream; name="data.bin"'
            data = blob if path == "/binary" else large
        elif path == "/empty-file":
            data = b""
        elif path == "/bad-type":
            h["Content-Type"] = "not a type"
        elif path == "/two-types":
            h["Content-Type"] = "text/html"
        elif path == "/tiny":
            data = bytes(range(5))
        elif path == "/compressed":
            h["Content-Encoding"] = "gzip"
            data = gzip.compress(b"abc" * 1024)
        elif path == "/missing":
            status = 404
        elif path == "/slow":
            time.sleep(0.25)
        elif path == "/stall":
            time.sleep(2.5)
        self.send_response(status)
        if path != "/segments/no-length":
            self.send_header("Content-Length", str(len(data) + (path in ("/partial", "/segments/truncated"))))
        if path == "/segments/duplicate":
            self.send_header("Content-range", h["Content-Range"])
        if path == "/segments/two-tags":
            self.send_header("ETag", '"other"')
        self.send_header("X-Check", "value")
        if path == "/two-types":
            self.send_header("Content-Type", "application/octet-stream")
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
        if self.path in ("/receive", "/custom-type", "/zero"):
            kind = "application/x-test" if self.path == "/custom-type" else "application/octet-stream"
            valid = (self.command == "POST" and self.headers.get_all("Content-Type") == [kind]
                     and data == (b"" if self.path == "/zero" else blob))
            self.send_response(201 if valid else 400)
            self.send_header("Content-Type", "application/vnd.measure+json; charset=utf-8")
            self.end_headers()
            self.wfile.write(('{"bytes":%d}' % len(data)).encode())
            return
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
    server.requests = []
    server.rechecks = 0
    server.revision = etag
    server.range_attempts = 0
    threading.Thread(target=server.serve_forever, daemon=True).start()
    url = f"http://127.0.0.1:{server.server_port}"
    # 限定ハンドルから実際に届いた要求も数える。別URL・書込要求は0件のまま。
    limited = f'変数 先 = "{url}/approved"\n変数 s = P["読取限定セッション"](先)\n'
    run(limited + """
表示(P["get"](s,先))
表示(P["request"](s,"HEAD",先,""))
表示(P["follow"](s,真))
表示(P["get"](s,先+"?other"))
表示(P["試行回数"](s))
表示(P["状態"](s))
表示(P["post"](s,先,"変更"))
表示(P["stream_open"](s,先+"/"))
表示(P["download_new"](s,先+"/","blocked.bin"))
表示(P["get_range"](s,先+"/",0,2))
表示(P["試行回数"](s))
表示(P["read_only_session"](先+"#target"))
表示(P["read_only_session"]("file:///unused"))
""", ["200","200","null","null","0","null","null","null","null","null","0","null","null"])
    assert server.requests == [("GET","/approved"),("HEAD","/approved")], server.requests
    run(f'変数 先 = "{url}/redirect"\n変数 s = P["read_only_session"](先)\n表示(P["get"](s,先))', ["302"])
    assert server.requests[-1] == ("GET","/redirect") and len(server.requests) == 3
    snippet=(root/"README.md").read_text(encoding="utf-8").split("## 明示的な操作だけで更新情報を読む",1)[1].split("```",2)[1].strip()
    run(snippet.replace("https://example.org/releases/latest.json", url+"/approved"), ["ok"])
    docs = (root / "README.md").read_text(encoding="utf-8").split("```jp\n")
    sample = docs[1].split("```")[0].split("\n", 1)[1].replace('H[', 'P[')
    loop = docs[2].split("```")[0].replace('H[', 'P[')
    run(sample.replace("http://127.0.0.1:8000", url), ["ok"])
    run('変数 s = P["session"]()\n' + loop.replace("http://127.0.0.1:8000/data", url + "/tiny"), ["5"])
    cache = docs[3].split("```")[0].split("\n", 1)[1].replace('H[', 'P[')
    run(cache.replace("http://127.0.0.1:8000", url), ["変更なし","304"], {"report.txt": b"cached"})
    example = (root / "examples/quickstart.jp").read_text(encoding="utf-8")
    run(example.split("\n", 1)[1].replace("http://127.0.0.1:8000", url), ["200", "ok"])
    run(example.split("\n", 1)[1].replace("http://127.0.0.1:8000", url + "/partial").replace("/partial/", "/partial"), ["null", None])
    prefix = f'変数 s = P["セッション"]()\n変数 u = "{url}"\n'
    workflow = (root / "examples/workflow.jp").read_text(encoding="utf-8")
    run(workflow.replace("http://127.0.0.1:8000", url),
        ["application/octet-stream","[0, 1, 2, 3]","真",'{"bytes":153600}'],
        {"測定データ.bin": blob})
    run(prefix + '''
表示(P["is_success"](s))
表示(P["get"](s,u+"/large"))
表示(P["is_success"](s))
表示(P["media_type"](s))
表示(P["check_response"](s,[],"APPLICATION/*"))
表示(P["bytes"](s))
表示(P["byte_slice"](s,1048574,4))
表示(P["byte_slice"](s,1048830,8))
表示(P["byte_slice"](s,1048832,1))
表示(P["byte_slice"](s,0,0))
表示(P["save_body"](s,"large.bin",偽))
表示(P["get"](s,u+"/tiny"))
表示(P["save_body"](s,"large.bin",偽))
表示(P["last_error"]())
表示(P["bytes"](s))
表示(P["media_type"](s))
表示(P["check_response"](s,[200],""))
表示(P["check_response"](s,[],"application/*"))
表示(P["last_error"]())
表示(P["save_body"](s,"tiny.bin",真))
表示(P["get"](s,u+"/missing"))
表示(P["成功"](s))
表示(P["check_response"](s,[],""))
表示(P["エラー"]())
表示(P["check_response"](s,[404,410],""))
表示(P["save_body"](s,"tiny.bin",真))
表示(P["status"](s))
表示(P["close"](s))
''', ["null","200","真","application/octet-stream","真","null","[254, 255, 0, 1]",
      "[254, 255]","[]","[]","真","200","null",None,"[0, 1, 2, 3, 4]","","真","null",None,
      "真","404","偽","null","想定外のHTTPステータス: 404","真","null","404","真"],
        {"large.bin": large, "tiny.bin": bytes(range(5))})
    run(prefix + '''
表示(P["download"](s,u+"/binary","raw.bin"))
表示(P["save_body"](s,"raw.bin",真))
表示(P["byte_slice"](s,0,1))
P["set_header"](s,"cOntent-TYpe","application/x-test")
表示(P["post_file"](s,u+"/custom-type","raw.bin"))
表示(P["media_type"](s))
表示(P["check_response"](s,[201],"application/*+json"))
表示(P["check_response"](s,[201],"application/json"))
表示(P["check_response"](s,[201],"application/*+xml"))
表示(P["body"](s))
P["set_header"](s,"Content-Type","")
表示(P["get"](s,u+"/empty-file"))
表示(P["本文保存"](s,"zero.bin",偽))
表示(P["post_file"](s,u+"/zero","zero.bin"))
表示(P["body"](s))
表示(P["post_file"](s,u,"."))
表示(P["status"](s))
表示(P["post_file"](s,u,"absent.bin"))
表示(P["post_file"](s,u,""))
表示(P["attempts"](s))
表示(P["close"](s))
''', ["200","null","null","201","application/vnd.measure+json","真","null","null",
      '{"bytes":153600}',"200","真","201",'{"bytes":0}',"null","null","null","null","0","真"],
        {"raw.bin": blob, "zero.bin": b""})
    run(prefix + '''
P["get"](s,u+"/binary")
表示(P["check_response"](s,[200,600],""))
表示(P["check_response"](s,[200],"*/json"))
表示(P["check_response"](s,[200],"application/**"))
表示(P["check_response"](s,[200],"application/*+"))
表示(P["check_response"](s,[200],"text/plain; charset=utf-8"))
表示(P["byte_slice"](s,-1,3))
表示(P["byte_slice"](s,153601,1))
表示(P["byte_slice"](s,0,1048577))
表示(P["save_body"](s,"",偽))
表示(P["save_body"](s,"raw.bin",1))
表示(P["status"](s))
P["get"](s,u+"/bad-type")
表示(P["media_type"](s))
P["get"](s,u+"/two-types")
表示(P["check_response"](s,[],"text/html"))
表示(P["last_error"]())
P["get"](s,u+"/empty")
表示(P["save_body"](s,"raw.bin",真))
表示(P["stream_open"](s,u+"/tiny"))
表示(P["stream_read"](s,2))
表示(P["save_body"](s,"raw.bin",真))
表示(P["byte_slice"](s,0,1))
表示(P["stream_read"](s,3))
表示(P["close"](s))
''', ["null"]*10 + ["200","null","null",None,"null","真","[0, 1]","null","null","[2, 3, 4]","真"])
    advanced = (root / "examples/advanced.jp").read_text(encoding="utf-8")
    run(advanced.replace("http://127.0.0.1:8000", url),
        ["先頭部分と全体のサイズ", f"[0, 65535, {len(blob)}]",
         "最終ステータスと最後の受信バイト数", "206", str(len(blob)-65536)], {"資料.part": blob})
    segments = prefix + '変数 base = u+"/segments/"\n変数 link = base+"data"\n'
    run(prefix + '''
表示(P["低速制限"](s,64,1))
表示(P["get"](s,u+"/stall"))
表示(P["last_error"]())
表示(P["status"](s))
表示(P["low_speed"](s,0,0))
表示(P["get"](s,u))
''', ["真","null",None,"null","真","200"])
    run(segments + '''
表示(P["transfer_info"](s))
表示(P["low_speed"](s,1,3))
表示(P["範囲取得"](s,link,254,5))
表示(P["bytes"](s))
表示(P["content_range"](s))
変数 details = P["転送情報"](s)
表示(details[0] >= details[1])
表示(details[1] >= 0)
表示(details[2])
表示(details[3])
表示(details[4])
表示(P["get_range"](s,link,153598,9))
表示(P["bytes"](s))
表示(P["範囲情報"](s))
表示(P["get_range"](s,link,153600,1))
表示(P["content_range"](s))
表示(P["get"](s,u+"/compressed"))
表示(P["content_range"](s))
表示(P["size"](s))
変数 wire = P["transfer_info"](s)
表示(wire[2] < 3072)
P["follow"](s,真)
表示(P["get"](s,u+"/redirect"))
変数 jump = P["transfer_info"](s)
表示(jump[4])
表示(P["post"](s,u,"hello"))
変数 sent = P["transfer_info"](s)
表示(sent[3])
表示(P["close"](s))
''', ["null","真","206","[254, 255, 0, 1, 2]","[254, 258, 153600]","真","真","5","0","0",
      "206","[254, 255]","[153598, 153599, 153600]","416","[null, null, 153600]","200","[]",
      "3072","真","200","1","201","5","真"])
    partial = segments + '''
変数 dest = "部分.bin"
表示(P["download_range"](s,link,dest,0,777))
変数 v = P["validators"](s)
'''
    run(partial + '''
P["retry"](s,1,1)
表示(P["resume_download"](s,base+"retry",dest,v[0]))
表示(P["attempts"](s))
表示(P["content_range"](s))
表示(P["size"](s))
表示(P["body"](s))
表示(P["再開ダウンロード"](s,link,dest,v[0]))
表示(P["close"](s))
''', ["206","206","2","[777, 153599, 153600]","152823","","416","真"], {"部分.bin": blob})
    run(partial + '''
表示(P["resume_download"](s,base+"full",dest,v[0]))
表示(P["size"](s))
表示(P["close"](s))
''', ["206","200","11","真"], {"部分.bin": b"replacement"})
    for case in ("offset", "bad", "short", "stale", "no-tag", "duplicate", "encoded",
                 "truncated", "no-length", "two-tags", "overflow", "multipart"):
        run(partial + f'''
表示(P["resume_download"](s,base+"{case}",dest,v[0]))
表示(P["エラー"]())
表示(P["status"](s))
表示(P["transfer_info"](s))
表示(P["get"](s,u))
''', ["206","null",None,"null","null","200"], {"部分.bin": blob[:777]})
    run(partial + '''
表示(P["download_range"](s,base+"full",dest,10,3))
表示(P["get_range"](s,base+"extra",0,4))
表示(P["get_range"](s,link,-1,4))
表示(P["get_range"](s,link,1,0))
表示(P["get_range"](s,link,0,2.5))
表示(P["resume_download"](s,link,dest,"W/"+v[0]))
表示(P["resume_download"](s,link,"missing.bin",v[0]))
P["limit"](s,778)
表示(P["resume_download"](s,link,dest,v[0]))
表示(P["get_range"](s,link,0,779))
P["set_header"](s,"Accept-Encoding","gzip")
表示(P["get_range"](s,link,0,1))
P["set_header"](s,"Accept-Encoding","")
P["follow"](s,真)
表示(P["get_range"](s,link,0,1))
表示(P["attempts"](s))
表示(P["low_speed"](s,0,1))
表示(P["low_speed"](s,100,3601))
表示(P["低速制限"](s,0,0))
表示(P["stream_open"](s,u+"/tiny"))
表示(P["low_speed"](s,1,2))
表示(P["transfer_info"](s))
表示(P["stream_cancel"](s))
''', ["206"] + ["null"]*11 + ["0","null","null","真","真","null","null","真"],
        {"部分.bin": blob[:777]})
    run(prefix + '''
表示(P["クエリ追加"](u+"/a?x=%2F#sec?y",[["q","a b&+#"],["q","日"],["a=b",2]]))
表示(P["add_query"](u+"/#?q",[["v",真],["empty",""]]))
表示(P["add_query"](u+"/?",[["x",1]]))
表示(P["add_query"](u+"/?x=1&",[["z",2]]))
表示(P["add_query"](u+"/?x=?#f",[["y",3]]))
表示(P["add_query"](u+"#a",[]))
表示(P["add_query"]("file:///a",[]))
表示(P["add_query"]("https://name:pass@example.org/",[]))
表示(P["add_query"]("http:///bad",[]))
表示(P["add_query"](u+"/a b",[]))
表示(P["add_query"](u,[["q"]]))
表示(P["クエリ追加"](u,[["q",[]]]))
表示(P["エラー"]())
''', [url+"/a?x=%2F&q=a%20b%26%2B%23&q=%E6%97%A5&a%3Db=2#sec?y",
      url+"/?v=true&empty=#?q",url+"/?x=1",url+"/?x=1&z=2",url+"/?x=?&y=3#f",
      url+"#a","null","null","null","null","null","null",None])
    run(prefix + '''
表示(P["検証子"](s))
表示(P["条件付き取得"](s,u+"/cache",["",""]))
表示(P["本文"](s))
変数 v = P["validators"](s)
表示(v)
表示(P["get_conditional"](s,u+"/conditions",v))
表示(P["body"](s))
表示(P["get_conditional"](s,u+"/cache",[v[0],""]))
表示(P["body"](s))
表示(P["検証子"](s))
表示(P["get_conditional"](s,u+"/cache",["",v[1]]))
表示(P["size"](s))
P["retry"](s,1,1)
表示(P["条件付き取得"](s,u+"/cache-retry",v))
表示(P["attempts"](s))
表示(P["get"](s,u+"/conditions"))
表示(P["body"](s))
表示(P["validators"](s))
表示(P["close"](s))
''', ["null","200","cached",f"[{etag}, {stamp}]","200",etag+"|"+stamp,
      "304","",f"[{etag}, ]","304","0","304","2","200","|","[, ]","真"])
    run(prefix + '''
変数 dest = "保存 先.bin"
表示(P["download"](s,u+"/blob",dest))
表示(P["条件付きダウンロード"](s,u+"/cache",dest,["",""]))
変数 v = P["検証子"](s)
表示(P["body"](s))
表示(P["download_conditional"](s,u+"/cache",dest,v))
表示(P["download_conditional"](s,u+"/missing",dest,v))
表示(P["download_conditional"](s,u+"/empty",dest,v))
表示(P["download_conditional"](s,u+"/range",dest,v))
表示(P["download_conditional"](s,u+"/partial",dest,v))
表示(P["status"](s))
P["limit"](s,2)
表示(P["download_conditional"](s,u+"/blob",dest,v))
表示(P["last_error"]())
表示(P["close"](s))
''', ["200","200","","304","404","204","206","null","null","null",None,"真"],
        {"保存 先.bin": b"cached"})
    run(prefix + '''
変数 link = u+"/revision"
表示(P["download_conditional"](s,link,"revision.bin",["",""]))
変数 v = P["validators"](s)
表示(v[0])
表示(P["条件付きダウンロード"](s,link,"revision.bin",v))
表示(P["受信量"](s))
変数 updated = P["検証子"](s)
表示(updated[0])
表示(P["get_conditional"](s,link,updated))
表示(P["close"](s))
''', ["200",etag,"200",str(len(blob)),'"rev-2"',"304","真"], {"revision.bin": blob})
    run(prefix + '''
P["get"](s,u+"/cache")
変数 v = P["validators"](s)
表示(P["get_conditional"](s,u,["bad",""]))
表示(P["last_error"]())
表示(P["status"](s))
表示(P["attempts"](s))
表示(P["get_conditional"](s,u,[v[0]]))
表示(P["get_conditional"](s,u,["","not-a-date"]))
表示(P["get_conditional"](s,u,["",v[1]+"\\nX-Test: value"]))
表示(P["download_conditional"](s,u,"",v))
P["set_header"](s,"If-NoNe-Match","*")
表示(P["get_conditional"](s,u,v))
P["set_header"](s,"If-None-Match","")
P["auth"](s,"key","Range","bytes=0-1")
表示(P["get_conditional"](s,u,v))
P["auth"](s,"none","","")
P["follow"](s,真)
表示(P["get_conditional"](s,u+"/redirect",v))
P["follow"](s,偽)
P["stream_open"](s,u+"/tiny")
表示(P["get_conditional"](s,u,v))
表示(P["stream_read"](s,5))
表示(P["stream_read"](s,5))
表示(P["get_conditional"](s,u+"/cache",v))
表示(P["close"](s))
''', ["null",None,"null","0","null","null","null","null","null","null","null",
      "null","[0, 1, 2, 3, 4]","[]","304","真"])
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
print("PASS loopback HTTP, binary POST, body saving, response checks, ranges, resume, metrics, low speed, queries, conditional GET, auth, cookies, retries, streams and atomic file transfer")
