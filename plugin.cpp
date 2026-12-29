#if defined(_WIN32) && !defined(WIN32_LEAN_AND_MEAN)
#define WIN32_LEAN_AND_MEAN
#endif
#include "common.hpp"
#include "output.hpp"
#include <curl/curl.h>
#include <thread>
#include <chrono>
#include <charconv>
#include <sys/stat.h>
#include <cstdio>

using Fields=vector<pair<string,string>>;
static string lower(string s){
    for(auto& c:s) if(c>='A'&&c<='Z') c+='a'-'A';
    return s;
}
static string trim(string s){
    auto i=s.find_first_not_of(" \t\r\n");
    return i==string::npos?"":s.substr(i,s.find_last_not_of(" \t\r\n")-i+1);
}
static string clean(const Value& v){
    auto x=str(v);
    for(unsigned char c:x)
        if((c<32&&c!='\t')||c==127) throw runtime_error("制御文字は使えません");
    return x;
}
static string token(const Value& v){
    auto x=str(v);
    check(!x.empty() && x.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789!#$%&'*+-.^_|~\x60")==string::npos,"不正な名前です");
    return x;
}
static void ok(CURLcode c){if(c!=CURLE_OK) throw runtime_error(curl_easy_strerror(c));}
static void multiOk(CURLMcode c){if(c!=CURLM_OK) throw runtime_error(curl_multi_strerror(c));}
struct List {
    curl_slist* p=nullptr;
    ~List(){clear();}
    void clear(){curl_slist_free_all(p);p=nullptr;}
    void add(const string& v){
        auto next=curl_slist_append(p,v.c_str());
        check(next,"ヘッダ作成失敗");
        p=next;
    }
};
static Value arrayOf(const string& s){
    check(s.size()<=1048576,"バイト配列は1 MiBまでです");
    auto r=hajimu_array();
    for(unsigned char c:s) hajimu_array_push(&r,hajimu_number(c));
    return r;
}
static string payload(const Value& v){
    if(v.type==VALUE_STRING) return str(v);
    string out;
    for(int i=0;i<len(v);++i) out+=char(integer(at(v,i),0,255));
    return out;
}
// Keep file I/O in this module: the libcurl DLL need not use our CRT or code page.
struct UploadFile {
    unique_ptr<FILE,decltype(&fclose)> fp{nullptr,fclose};
    curl_off_t size=0;
    explicit UploadFile(const string& name){
        auto path=fs::u8path(name);
        error_code ec;
        check(fs::is_regular_file(path,ec),"通常ファイルが必要です");
#ifdef _WIN32
        fp.reset(_wfopen(path.c_str(),L"rb"));
        struct _stat64 info{};
        check(fp&&_fstat64(_fileno(fp.get()),&info)==0&&
              (info.st_mode&_S_IFMT)==_S_IFREG&&info.st_size>=0,"送信ファイルの確認失敗");
#else
        fp.reset(fopen(path.c_str(),"rb"));
        struct stat info{};
        check(fp&&fstat(fileno(fp.get()),&info)==0&&S_ISREG(info.st_mode)&&info.st_size>=0,
              "送信ファイルの確認失敗");
#endif
        size=curl_off_t(info.st_size);
    }
    static size_t read(char* buffer,size_t width,size_t count,void* data) noexcept {
        auto f=static_cast<FILE*>(data);
        auto n=fread(buffer,1,width*count,f);
        return ferror(f)?CURL_READFUNC_ABORT:n;
    }
    static int seek(void* data,curl_off_t offset,int origin) noexcept {
        auto f=static_cast<FILE*>(data);
#ifdef _WIN32
        int rc=_fseeki64(f,offset,origin);
#else
        int rc=fseeko(f,offset,origin);
#endif
        return rc==0?CURL_SEEKFUNC_OK:CURL_SEEKFUNC_FAIL;
    }
};
struct Session {
    CURL* easy=curl_easy_init();
    CURLM* multi=curl_multi_init();
    List headers;
    Fields defaults,received;
    string auth,user,secret,key,method,url,data,body,reason,effective;
    unique_ptr<Output> file;
    unique_ptr<curl_mime,decltype(&curl_mime_free)> mime{nullptr,curl_mime_free};
    vector<UploadFile> inputs;
    long timeout=30000,connect=5000,status=0;
    int retries=0,delay=200,attempts=0;
    size_t limit=16*1024*1024,total=0,headerBytes=0;
    bool follow=false,active=false,paused=false,ready=false,stream=false;
    char error[CURL_ERROR_SIZE]{};
    ~Session(){
        stop();
        mime.reset();
        if(easy) curl_easy_cleanup(easy);
        if(multi) curl_multi_cleanup(multi);
    }
    void stop(){
        if(active) curl_multi_remove_handle(multi,easy);
        active=paused=false;
    }
    void idle(){check(!active&&!(stream&&ready&&!body.empty()),"ストリーム読取中です");}
    template<class T> void set(CURLoption opt,T x){ok(curl_easy_setopt(easy,opt,x));}
    string header(const string& name){
        for(auto it=received.rbegin();it!=received.rend();++it)
            if(lower(it->first)==name) return it->second;
        return "";
    }
    static size_t onHeader(char* p,size_t a,size_t b,void* ctx) noexcept {
        auto& s=*static_cast<Session*>(ctx);
        size_t n=a*b;
        try{
            if((s.headerBytes+=n)>262144){s.reason="応答ヘッダ上限";return 0;}
            string line(p,n);
            if(line.rfind("HTTP/",0)==0){
                s.received.clear();
                s.body.clear();
                s.total=0;
                auto space=line.find(' ');
                if(space!=string::npos) from_chars(line.data()+space+1,line.data()+n,s.status);
            }else if(auto i=line.find(':');i!=string::npos){
                if(s.received.size()>=1024||line.find('\0')!=string::npos){
                    s.reason="応答ヘッダが不正または件数上限です";
                    return 0;
                }
                s.received.emplace_back(line.substr(0,i),trim(line.substr(i+1)));
            }
            return n;
        }catch(...){return 0;}
    }
    static size_t onData(char* p,size_t a,size_t b,void* ctx) noexcept {
        auto& s=*static_cast<Session*>(ctx);
        size_t n=a*b;
        try{
            if(s.active && s.body.size()+n>65536){
                s.paused=true;
                return CURL_WRITEFUNC_PAUSE;
            }
            if(n>s.limit-s.total){s.reason="受信サイズ上限";return 0;}
            if(s.file){
                if(s.status>=200&&s.status<300) s.file->append(p,n);
            }else s.body.append(p,n);
            s.total+=n;
            return n;
        }catch(...){return 0;}
    }
    void prepare(const string& upload,Args parts=nullptr){
        curl_easy_reset(easy); // Retains cookies and connection caches.
        mime.reset();
        headers.clear();
        body.clear();received.clear();effective.clear();reason.clear();
        ready=false;
        headerBytes=total=status=0;
        error[0]=0;
        set(CURLOPT_ERRORBUFFER,error);
        set(CURLOPT_NOSIGNAL,1L);
        set(CURLOPT_URL,url.c_str());
        set(CURLOPT_PROTOCOLS_STR,"http,https");
        set(CURLOPT_REDIR_PROTOCOLS_STR,lower(url).rfind("https:",0)==0?"https":"http,https");
        set(CURLOPT_DISALLOW_USERNAME_IN_URL,1L);
        set(CURLOPT_FOLLOWLOCATION,long(follow));
        set(CURLOPT_MAXREDIRS,5L);
        set(CURLOPT_TIMEOUT_MS,timeout);
        set(CURLOPT_CONNECTTIMEOUT_MS,connect);
        set(CURLOPT_COOKIEFILE,"");
        set(CURLOPT_ACCEPT_ENCODING,"");
        set(CURLOPT_USERAGENT,"hajimu_http/0.1");
        set(CURLOPT_WRITEFUNCTION,onData);
        set(CURLOPT_WRITEDATA,this);
        set(CURLOPT_HEADERFUNCTION,onHeader);
        set(CURLOPT_HEADERDATA,this);
        for(auto& h:defaults){
            auto k=lower(h.first);
            check(!follow||k=="accept"||k=="accept-language"||k=="user-agent"||k=="content-type",
                  "独自ヘッダ使用時は転送追従不可");
            headers.add(h.first+(h.second.empty()?";":": "+h.second));
        }
        if(auth=="basic"||auth=="digest"){
            set(CURLOPT_HTTPAUTH,long(auth=="basic"?CURLAUTH_BASIC:CURLAUTH_DIGEST));
            set(CURLOPT_USERNAME,user.c_str());
            set(CURLOPT_PASSWORD,secret.c_str());
        }else if(auth=="bearer") headers.add("Authorization: Bearer "+secret);
        else if(auth=="key"){
            check(!follow,"APIキー使用時は転送追従不可");
            headers.add(key+": "+secret);
        }
        set(CURLOPT_HTTPHEADER,headers.p);
        if(parts){
            check(len(*parts)>0&&len(*parts)<=1024,"パート数は1〜1024です");
            mime.reset(curl_mime_init(easy));
            check(bool(mime),"フォーム初期化失敗");
            for(int i=0;i<len(*parts);++i){
                auto& row=at(*parts,i);
                check(len(row)==2||len(row)==3,"パート形式エラー");
                auto part=curl_mime_addpart(mime.get());
                check(part,"パート初期化失敗");
                ok(curl_mime_name(part,clean(at(row,0)).c_str()));
                if(len(row)==3){
                    auto path=clean(at(row,1));
                    auto& src=inputs.emplace_back(path);
                    ok(curl_mime_data_cb(part,src.size,UploadFile::read,UploadFile::seek,nullptr,src.fp.get()));
                    auto name=fs::u8path(path).filename().u8string();
                    ok(curl_mime_filename(part,name.c_str()));
                    ok(curl_mime_type(part,clean(at(row,2)).c_str()));
                }else{
                    auto value=payload(at(row,1));
                    ok(curl_mime_data(part,value.data(),value.size()));
                }
            }
            set(CURLOPT_MIMEPOST,mime.get());
        }else if(!upload.empty()){
            auto& src=inputs.emplace_back(upload);
            set(CURLOPT_UPLOAD,1L);
            set(CURLOPT_READFUNCTION,UploadFile::read);
            set(CURLOPT_READDATA,src.fp.get());
            set(CURLOPT_SEEKFUNCTION,UploadFile::seek);
            set(CURLOPT_SEEKDATA,src.fp.get());
            set(CURLOPT_INFILESIZE_LARGE,src.size);
        }else if(method=="HEAD") set(CURLOPT_NOBODY,1L);
        else if(method!="GET"){
            if(!data.empty()||method=="POST"||method=="PATCH"||method=="PUT"){
                set(CURLOPT_POSTFIELDSIZE_LARGE,curl_off_t(data.size()));
                set(CURLOPT_POSTFIELDS,data.c_str());
            }
            if(method!="POST") set(CURLOPT_CUSTOMREQUEST,method.c_str());
        }
    }
    void finish(CURLcode code){
        inputs.clear();
        if(code!=CURLE_OK) throw runtime_error(!reason.empty()?reason:error[0]?error:curl_easy_strerror(code));
        ok(curl_easy_getinfo(easy,CURLINFO_RESPONSE_CODE,&status));
        char* p=nullptr;
        ok(curl_easy_getinfo(easy,CURLINFO_EFFECTIVE_URL,&p));
        effective=p?p:"";
        ready=true;
    }
    bool transient(CURLcode c){
        if(c==CURLE_OK) return status==408||status==429||status==500||status==502||status==503||status==504;
        return c==CURLE_OPERATION_TIMEDOUT||c==CURLE_COULDNT_CONNECT||c==CURLE_COULDNT_RESOLVE_HOST||
               c==CURLE_SEND_ERROR||c==CURLE_RECV_ERROR||c==CURLE_PARTIAL_FILE||c==CURLE_GOT_NOTHING;
    }
    Value run(string dest="",string upload="",Args parts=nullptr,bool replace=true){
        attempts=0;
        for(;;){
            ++attempts;
            prepare(upload,parts);
            if(!dest.empty()) file=make_unique<Output>(dest);
            auto c=curl_easy_perform(easy);
            auto output=std::move(file);
            if(attempts>retries||(method!="GET"&&method!="HEAD")||!transient(c)){
                finish(c);
                if(output && status>=200 && status<300){
                    ready=false;
                    output->finish(replace);
                    ready=true;
                }
                return hajimu_number(status);
            }
            output.reset();
            int ms=min(30000,delay<<(attempts-1));
            curl_off_t after=0;
            ok(curl_easy_getinfo(easy,CURLINFO_RETRY_AFTER,&after));
            if(after>30){finish(c);return hajimu_number(status);}
            this_thread::sleep_for(chrono::milliseconds(max(ms,int(after)*1000)));
        }
    }
    Value read(int count){
        check(stream&&(active||ready),"有効なストリームがありません");
        try{
            while(active&&body.empty()){
                if(paused){
                    paused=false;
                    ok(curl_easy_pause(easy,CURLPAUSE_CONT));
                }
                int running=0;
                multiOk(curl_multi_perform(multi,&running));
                if(!running){
                    int left=0;
                    auto msg=curl_multi_info_read(multi,&left);
                    check(msg && msg->msg==CURLMSG_DONE,"ストリーム終了失敗");
                    auto result=msg->data.result;
                    stop();
                    finish(result);
                }else if(body.empty()) multiOk(curl_multi_poll(multi,nullptr,0,500,nullptr));
            }
            Value out=arrayOf(body.substr(0,count));
            body.erase(0,count);
            return out;
        }catch(...){stop();body.clear();throw;}
    }
};
static Handles<unique_ptr<Session>> sessions;
static Session& session(Args a){return *sessions.get(a[0]);}
static Session& idle(Args a){auto& s=session(a);s.idle();return s;}
static Value create(int,Args){
    static auto init=curl_global_init(CURL_GLOBAL_DEFAULT);
    ok(init);
    auto s=make_unique<Session>();
    check(s->easy&&s->multi,"初期化失敗");
    return sessions.add(std::move(s));
}
static Value destroy(int,Args a){return sessions.close(a[0]);}
static Value yes(){return hajimu_bool(true);}
static string headerKey(const Value& v){
    auto k=token(v),l=lower(k);
    check(l!="host"&&l!="content-length"&&l!="transfer-encoding"&&l!="authorization"&&l!="proxy-authorization"&&l!="cookie","予約ヘッダです");
    return k;
}
static Value setHeader(int,Args a){
    auto& fields=idle(a).defaults;
    auto k=headerKey(a[1]),v=clean(a[2]);
    fields.erase(remove_if(fields.begin(),fields.end(),[&](auto& p){return lower(p.first)==lower(k);}),fields.end());
    if(!v.empty()) fields.emplace_back(k,v);
    return yes();
}
static Value authenticate(int,Args a){
    auto& s=idle(a);
    auto kind=lower(str(a[1])),name=clean(a[2]),value=clean(a[3]);
    check(kind=="none"||kind=="basic"||kind=="digest"||kind=="bearer"||kind=="key","未対応の認証方式");
    if(kind=="key") s.key=headerKey(a[2]);
    s.auth=kind;s.user=name;s.secret=value;
    return yes();
}
static Value retry(int,Args a){
    auto& s=idle(a);
    int n=integer(a[1],0,6),d=integer(a[2],0,30000);
    s.retries=n;s.delay=d;
    return yes();
}
static Value timeoutMs(int,Args a){
    auto& s=idle(a);
    int c=integer(a[1],1,3600000),t=integer(a[2],1,3600000);
    s.connect=c;s.timeout=t;
    return yes();
}
static Value redirects(int,Args a){
    check(a[1].type==VALUE_BOOL,"真偽値が必要です");
    idle(a).follow=a[1].boolean;
    return yes();
}
static Value maxSize(int,Args a){idle(a).limit=integer(a[1],1);return yes();}
static Value cookies(int,Args a){
    List list;
    ok(curl_easy_getinfo(idle(a).easy,CURLINFO_COOKIELIST,&list.p));
    auto out=hajimu_array();
    for(auto p=list.p;p;p=p->next) hajimu_array_push(&out,textValue(p->data));
    return out;
}
static Value clearCookies(int,Args a){idle(a).set(CURLOPT_COOKIELIST,"ALL");return yes();}
static Value addCookie(int,Args a){
    auto row=clean(a[1]);
    check(count(row.begin(),row.end(),'\t')==6&&!row.empty()&&row[0]!='\t',"Netscape形式が必要です");
    idle(a).set(CURLOPT_COOKIELIST,row.c_str());
    return yes();
}
static string encode(const string& x){
    check(x.size()<=INT32_MAX,"長さ上限");
    unique_ptr<char,decltype(&curl_free)> p(curl_easy_escape(nullptr,x.c_str(),int(x.size())),curl_free);
    check(bool(p),"URLエンコード失敗");
    return p.get();
}
static Value escapeUrl(int,Args a){return textValue(encode(str(a[0])));}
static Value form(int,Args a){
    string r;
    for(int i=0;i<len(a[0]);++i){
        auto& row=at(a[0],i);
        check(len(row)==2,"名前と値が必要です");
        if(i) r+="&";
        r+=encode(str(at(row,0)))+"="+encode(scalar(at(row,1)));
    }
    return textValue(r);
}

// Invalidate the previous response even if argument conversion fails.
template<Value(*fn)(int,Args)> static Value fresh(int n,Args a){
    auto& s=idle(a);
    s.stream=s.ready=false;
    s.attempts=0;
    s.received.clear();
    s.body.clear();
    try{return fn(n,a);}
    catch(...){
        s.ready=false;
        s.inputs.clear();
        s.body.clear();
        throw;
    }
}
static Session& beginRequest(Args a,string method,const Value& url,string body=""){
    auto& s=session(a);
    auto u=clean(url),l=lower(u);
    check(l.rfind("http://",0)==0||l.rfind("https://",0)==0,"HTTP(S) URLが必要です");
    for(char& c:method) if(c>='a'&&c<='z') c-='a'-'A';
    check((method!="GET"&&method!="HEAD")||body.empty(),"GET/HEAD本文は使用不可");
    s.method=method;s.url=u;s.data=std::move(body);
    return s;
}
static Value request(int,Args a){return beginRequest(a,token(a[1]),a[2],payload(a[3])).run();}
static Value getUrl(int,Args a){return beginRequest(a,"GET",a[1]).run();}
static Value postUrl(int,Args a){return beginRequest(a,"POST",a[1],payload(a[2])).run();}
static Value multipart(int,Args a){return beginRequest(a,"POST",a[1]).run("","",a+2);}
template<bool replace> static Value transfer(int,Args a){
    auto path=str(a[2]);
    check(!path.empty(),"保存先が必要です");
    return beginRequest(a,"GET",a[1]).run(path,"",nullptr,replace);
}
static Value upload(int,Args a){
    auto path=str(a[2]);
    check(!path.empty(),"送信元が必要です");
    return beginRequest(a,"PUT",a[1]).run("",path);
}
static Value start(int,Args a){
    auto& s=beginRequest(a,"GET",a[1]);
    s.prepare("");
    multiOk(curl_multi_add_handle(s.multi,s.easy));
    s.active=s.stream=true;
    s.attempts=1;
    return yes();
}
static Value chunk(int,Args a){return session(a).read(integer(a[1],1,65536));}
static Value cancel(int,Args a){
    auto& s=session(a);
    check(s.stream,"ストリームがありません");
    s.stop();s.stream=false;s.ready=false;s.body.clear();
    return yes();
}
static Session& response(Args a){
    auto& s=session(a);
    check(s.ready|| (s.active&&s.status),"応答がありません");
    return s;
}
static Value code(int,Args a){return hajimu_number(response(a).status);}
static Value effective(int,Args a){return textValue(response(a).effective);}
static Value sizeOf(int,Args a){return hajimu_number(response(a).total);}
static Value attempts(int,Args a){return hajimu_number(session(a).attempts);}
static Value body(int,Args a){
    auto& s=response(a);
    check(!s.stream,"ストリーム読取を使用してください");
    return textValue(s.body);
}
static Value bytes(int,Args a){
    auto& s=response(a);
    check(!s.stream,"ストリーム読取を使用してください");
    return arrayOf(s.body);
}
static Value header(int,Args a){return textValue(response(a).header(lower(token(a[1]))));}
static Value headerValues(int,Args a){
    auto& s=response(a);
    auto name=lower(token(a[1]));
    auto out=hajimu_array();
    for(auto& h:s.received)
        if(lower(h.first)==name) hajimu_array_push(&out,textValue(h.second));
    return out;
}
static Value headers(int,Args a){
    auto& fields=response(a).received;
    auto r=hajimu_array();
    for(auto& h:fields){
        auto row=hajimu_array();
        hajimu_array_push(&row,textValue(h.first));
        hajimu_array_push(&row,textValue(h.second));
        hajimu_array_push(&r,row);
    }
    return r;
}
PLUGIN("hajimu_http",
    API("セッション","session",create,0), API("閉じる","close",destroy,1),
    API("ヘッダ設定","set_header",setHeader,3), API("認証","auth",authenticate,4),
    API("再試行","retry",retry,3), API("タイムアウト","timeout",timeoutMs,3),
    API("転送追従","follow",redirects,2), API("受信上限","limit",maxSize,2),
    API("クッキー一覧","cookies",cookies,1), API("クッキー追加","add_cookie",addCookie,2),
    API("クッキー消去","clear_cookies",clearCookies,1),
    API("URL符号化","url_encode",escapeUrl,1), API("フォーム","form",form,1),
    API("要求","request",fresh<request>,4), API("取得","get",fresh<getUrl>,2), API("送信","post",fresh<postUrl>,3),
    API("複合送信","multipart",fresh<multipart>,3),
    API("ダウンロード","download",fresh<transfer<true>>,3), API("アップロード","upload",fresh<upload>,3),
    API("新規ダウンロード","download_new",fresh<transfer<false>>,3),
    API("ストリーム開始","stream_open",fresh<start>,2), API("ストリーム読取","stream_read",chunk,2),
    API("ストリーム中止","stream_cancel",cancel,1), API("状態","status",code,1),
    API("最終URL","effective_url",effective,1), API("受信量","size",sizeOf,1),
    API("試行回数","attempts",attempts,1), API("本文","body",body,1),
    API("バイト列","bytes",bytes,1), API("ヘッダ","header",header,2),
    API("ヘッダ値一覧","header_values",headerValues,2), API("ヘッダ一覧","headers",headers,1))
