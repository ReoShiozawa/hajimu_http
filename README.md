# hajimu_http

## 公式パッケージの導入

v0.1.1 の対象は macOS arm64、Linux x64（Ubuntu 24.04）、Windows x64（MSYS2 UCRT64）です。はじむ v1.6.0 を使用します。
新しいプロジェクトでは最初に `nihongo pkg init` を実行します。

```sh
nihongo pkg add hajimu_http
```

はじむからは `取り込む "hajimu_http" として P` で使用できます。
以下のビルド手順はソースから開発する場合のものです。

## ソースビルドの依存関係

C++17、make、libcurl 7.85以降を使用します。実行時に Python や curl コマンドは不要です。

- macOS: Xcode Command Line Tools のコンパイラとSDKの libcurl。
- Ubuntu 24.04 x64: `g++ make pkg-config libcurl4-openssl-dev`。実行時は `libcurl4t64`、試験は `python3`。
- Windows x64: MSYS2 UCRT64 シェルで `make`、`mingw-w64-ucrt-x86_64-gcc`、
  `mingw-w64-ucrt-x86_64-pkgconf`、`mingw-w64-ucrt-x86_64-curl`。
  試験には `mingw-w64-ucrt-x86_64-python` を使います。

Linux と UCRT64 は `pkg-config libcurl` を使用します。Windows では
libcurl とその依存DLLを読み込めるように、UCRT64 の bin を PATH に含めます。
試験例: `make test PYTHON=python3 HAJIMU=C:/tools/hajimu.exe`。
Python は UCRT64 のネイティブ版（`os.name == "nt"`）を使用します。

```sh
make
make test HAJIMU=../../../jp/nihongo
# 127.0.0.1:8000 にテキストを返すHTTPサーバーがある場合
../../../jp/nihongo examples/quickstart.jp
```

テストのみ Python 3 標準ライブラリで 127.0.0.1 の動的ポートを使用します。

```jp
取り込む "hajimu_http" として H
変数 s = H["セッション"]()
H["再試行"](s,2,200)
変数 status = H["取得"](s,"http://127.0.0.1:8000/")
もし status == 200 なら
    表示(H["本文"](s))
終わり
H["閉じる"](s)
```

## 呼出規約

日英どちらの名前でも同じ関数です。設定と終了は成功時に真。通信は
**404や503も数値のHTTPステータス**を返し、通信・引数エラーは null。
直後に エラー / last_error() または エラー情報 / error_info() を確認します。
次の通常API呼出でエラーは消えます。応答はセッションの直近1件のみ。
次の要求を開始すると、引数・通信・ファイル保存の失敗時も古い応答は無効です。
ストリーム読取中に拒否された別の要求は、進行中のストリームを変更しません。
応答ヘッダは1試行あたり途中の応答を含め計256 KiB、各応答1024項目までです。

| 日本語 / English | 引数と動作 |
|---|---|
| セッション / session | () → s。Cookie・接続・設定を保持。同時操作不可 |
| 閉じる / close | (s) 転送中も破棄可能 |
| ヘッダ設定 / set_header | (s,名前,値) 空文字で削除。Host、Content-Length、Transfer-Encoding、Authorization、Proxy-Authorization、Cookie は予約 |
| 認証 / auth | (s,方式,名前,秘密) basic/digest は利用者名とパスワード、bearer は空文字とトークン、key はヘッダ名と値、none は空文字2個 |
| タイムアウト / timeout | (s,接続ms,全体ms) 各1〜3600000、既定5000と30000。1試行ごと |
| 受信上限 / limit | (s,バイト) 1〜2147483647、既定16 MiB。展開後、ファイル・ストリームも対象 |
| 転送追従 / follow | (s,真偽) 既定は偽。最大5回、HTTPS開始時はHTTPS限定。key認証や独自ヘッダは併用不可（Accept、Accept-Language、User-Agent、Content-Typeを除く） |
| 再試行 / retry | (s,追加回数,初回待機ms) 0〜6回、0〜30000ms。既定0回。同期GET/HEADのみ。接続・名前解決・タイムアウト・一部の転送失敗と408/429/500/502/503/504で指数待機。最大30秒、Retry-Afterが30秒超なら再試行せず返す |
| クッキー一覧 / cookies | (s) → Netscape形式の行配列。機密情報として扱う |
| クッキー追加 / add_cookie | (s,行) 一覧の1行を復元。形式の詳細検査はlibcurl依存、不正な行は無視される場合あり |
| クッキー消去 / clear_cookies | (s) 全削除 |
| URL符号化 / url_encode | (文字列) URLの構成要素をパーセント符号化 |
| フォーム / form | ([[名前,値],...]) → クエリ文字列。重複可 |
| 取得 / get | (s,URL) |
| 送信 / post | (s,URL,本文) 文字列または0〜255の整数配列 |
| 要求 / request | (s,メソッド,URL,本文) GET/HEADは空文字を指定。JSONはContent-Typeを明示 |
| 複合送信 / multipart | (s,URL,パート配列) POST。各パートは [名前,本文] または [名前,ファイルパス,MIME型]。1〜1024件。Content-Typeは自動 |
| アップロード / upload | (s,URL,パス) 通常ファイルをPUT |
| ダウンロード / download | (s,URL,パス) 一時ファイルに逐次書込。2xxで転送完了時のみ置換。本文は保持しない |
| 新規ダウンロード / download_new | (s,URL,パス) 2xx完了後に新規作成のみ。保存時に既存パスがあれば変更せず null |
| 状態 / status、最終URL / effective_url | (s) ステータス、完了後のURL |
| 試行回数 / attempts、受信量 / size | (s) 初回を含む試行数、最終応答の受信バイト数 |
| 本文 / body、バイト列 / bytes | (s) 文字列（文字コード変換なし、NUL不可）、整数配列（1 MiBまで） |
| ヘッダ / header | (s,名前) 大小文字を無視して最後の値。なければ空文字 |
| ヘッダ値一覧 / header_values | (s,名前) 同名ヘッダの値を受信順の配列で取得。大小文字を無視し、なければ []。カンマで分割しない |
| ヘッダ一覧 / headers | (s) → [[名前,値],...] 重複を保持 |

保存時は保存先と同じディレクトリに一時ファイルを作ります。
新規ダウンロードはmacOS・Linuxではハードリンク、Windowsでは上書きなしの移動を使います。
ファイルパスはUTF-8で渡します。Windowsでは `C:/data/測定 資料/試料.bin` のように
スラッシュで記述できます。PUTとmultipartはバイナリで読み、添付のファイル名には
ディレクトリを含めません。multipartは全添付を同時に開くため、OSのファイル数制限にも従います。
上書き拒否は転送完了後に判定します。4xx・5xxでは保存せずステータスを返します。
例: `H["download_new"](s,url,"report.csv")`、`H["header_values"](s,"Link")`。

## ストリーミング

ストリーム開始 / stream_open(s,URL) でGETを予約し、ストリーム読取 /
stream_read(s,最大バイト数) で実際に通信します。1〜65536を指定し、短い読み取りも
許容してください。整数配列、終端で []、失敗で null。**4xx/5xxの本文も届きます**。
最初の読取後に状態を確認してください。途中終了はストリーム中止 / stream_cancel(s)。
自動再試行なし。バッファは最大64 KiB（libcurl内部を除く）。読取間隔もタイムアウトに注意。
転送完了後も読み残しがあれば次の要求は拒否します。最後まで読むか中止してください。

```jp
H["stream_open"](s,"http://127.0.0.1:8000/data")
変数 part = H["stream_read"](s,4096)
変数 reading = 真
while reading:
    もし is_null(part) なら
        表示(H["エラー"]())
        reading = 偽
    それ以外
        もし 長さ(part) == 0 なら
            reading = 偽
        それ以外
            表示(長さ(part))
            part = H["stream_read"](s,4096)
        終わり
    終わり
end
```

HTTP/HTTPS専用。TLS検証はlibcurl既定。認証・設定は別URLへの明示的な要求にも残るため、
異なる送信先には別セッションを使い、秘密はHTTPSで送信してください。
Cookieの永続化、OAuthトークン更新、非同期並列通信は行いません。
試験対象はローカルHTTPのみで、外部TLSやプロキシ環境は未検証です。
