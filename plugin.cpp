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
static bool isToken(const string& x){
    return !x.empty()&&x.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789!#$%&'*+-.^_|~\x60")==string::npos;
}
static string token(const Value& v){
    auto x=str(v);
    check(isToken(x),"不正な名前です");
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
static string singleHeader(const Fields& fields,const string& name){
    string result;
    for(auto& h:fields) if(lower(h.first)==name){
        check(result.empty()&&!h.second.empty(),"応答ヘッダが空または重複しています");
        result=h.second;
    }
    return result;
}
struct ContentRange {
    uint64_t first=0,last=0,size=0;
    bool unsatisfied=false;
    explicit ContentRange(const string& value){
        check(lower(value.substr(0,6))=="bytes ","Content-Rangeが必要です");
        auto p=value.data()+6,end=value.data()+value.size();
        auto number=[&](uint64_t& x){
            auto result=from_chars(p,end,x);
            check(result.ec==errc()&&x<=9007199254740991ULL,"範囲の数値が不正です");
            p=result.ptr;
        };
        unsatisfied=p!=end&&*p=='*';
        if(unsatisfied) ++p;
        else{
            number(first);
            check(p!=end&&*p++=='-',"範囲の区切りが不正です");
            number(last);
        }
        check(p!=end&&*p++=='/',"総バイト数が必要です");
        number(size);
        check(p==end&&(unsatisfied||(first<=last&&last<size)),"Content-Rangeが不正です");
    }
};
struct ByteRange {
    size_t start=0,count=0;
    string etag,path;
    bool resume()const{return !etag.empty();}
    void copyPrefix(Output& dest)const{
        // 既存ファイルは開いたまま置換せず、一時ファイルへ順に複写する。
        UploadFile src(path);
        check(src.size==curl_off_t(start),"再開元のサイズが変更されました");
        char buffer[65536];
        for(size_t left=start;left;){
            size_t n=fread(buffer,1,min(sizeof(buffer),left),src.fp.get());
            check(n>0,"再開元の読取失敗");
            dest.append(buffer,n);
            left-=n;
        }
    }
    void validate(long status,const Fields& fields,size_t total)const{
        if(status!=206&&status!=200) return;
        auto encoding=lower(singleHeader(fields,"content-encoding"));
        check(encoding.empty()||encoding=="identity","圧縮された範囲応答です");
        check(lower(singleHeader(fields,"content-type")).rfind("multipart/",0)!=0,
              "複数範囲は使用できません");
        auto value=singleHeader(fields,"content-range");
        auto length=singleHeader(fields,"content-length");
        auto transfer=lower(singleHeader(fields,"transfer-encoding"));
        check((length.empty()||length==to_string(total))&&
              (transfer.empty()||(transfer=="chunked"&&length.empty())),
              "範囲応答の転送長が不正です");
        if(status==200){
            // If-Range 不一致時だけ、長さを確認できる全体応答で置換する。
            check(resume()&&value.empty()&&!length.empty(),"完全な代替応答が必要です");
            return;
        }
        ContentRange r(value);
        check(!r.unsatisfied&&r.first==start&&r.last-r.first+1==total&&
              total==min<uint64_t>(count,r.size-r.first),"要求と応答の範囲が一致しません");
        auto receivedTag=singleHeader(fields,"etag");
        if(resume()) check(r.last+1==r.size&&receivedTag==etag,
                           "再開時のETagまたは終端が一致しません");
    }
};
struct Session {
    CURL* easy=curl_easy_init();
    CURLM* multi=curl_multi_init();
    List headers;
    Fields defaults,received;
    string auth,user,secret,key,method,url,data,body,reason,effective;
    string allowedReadUrl;  // 空でなければ作成時に指定した1 URLの GET/HEAD 専用。
    unique_ptr<Output> file;
    unique_ptr<curl_mime,decltype(&curl_mime_free)> mime{nullptr,curl_mime_free};
    vector<UploadFile> inputs;
    ByteRange range;
    long timeout=30000,connect=5000,status=0;
    long minSpeed=0,speedWindow=0;
    int retries=0,delay=200,attempts=0;
    size_t limit=16*1024*1024,total=0,headerBytes=0;
    bool follow=false,active=false,paused=false,ready=false,stream=false;
    bool fileResponse=false;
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
            if(s.range.count){
                if(s.status==200&&!s.range.resume()){s.reason="範囲要求が無視されました";return 0;}
                if(s.status==206&&n>s.range.count-s.total){s.reason="要求した範囲を超えました";return 0;}
            }
            if(s.file){
                if(n&&!s.total&&s.status==206&&s.range.resume()) s.range.copyPrefix(*s.file);
                if(s.status>=200&&s.status<300) s.file->append(p,n);
            }else s.body.append(p,n);
            s.total+=n;
            return n;
        }catch(...){return 0;}
    }
    void prepare(const string& upload,Args parts=nullptr,const Fields* conditions=nullptr){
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
        set(CURLOPT_LOW_SPEED_LIMIT,minSpeed);
        set(CURLOPT_LOW_SPEED_TIME,speedWindow);
        set(CURLOPT_COOKIEFILE,"");
        set(CURLOPT_ACCEPT_ENCODING,range.count?"identity":"");
        if(range.count){
            // バイト位置は圧縮前後で異なるため、自動展開しない。
            set(CURLOPT_HTTP_CONTENT_DECODING,0L);
            string spec="Range: bytes="+to_string(range.start)+"-";
            if(range.resume()) headers.add("If-Range: "+range.etag);
            else spec+=to_string(range.start+range.count-1);
            headers.add(spec);
        }
        set(CURLOPT_USERAGENT,"hajimu_http/0.1");
        set(CURLOPT_WRITEFUNCTION,onData);
        set(CURLOPT_WRITEDATA,this);
        set(CURLOPT_HEADERFUNCTION,onHeader);
        set(CURLOPT_HEADERDATA,this);
        bool hasType=auth=="key"&&lower(key)=="content-type";
        for(auto& h:defaults){
            auto k=lower(h.first);
            if(k=="content-type") hasType=true;
            check(!follow||k=="accept"||k=="accept-language"||k=="user-agent"||k=="content-type",
                  "独自ヘッダ使用時は転送追従不可");
            headers.add(h.first+(h.second.empty()?";":": "+h.second));
        }
        if(!upload.empty()&&method=="POST"&&!hasType)
            headers.add("Content-Type: application/octet-stream");
        // 条件は今回の各試行だけに付け、セッション設定には残さない。
        if(conditions) for(auto& h:*conditions) headers.add(h.first+": "+h.second);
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
            // 生のファイルを配列に展開せず、POST と PUT で同じ読取処理を使う。
            if(method=="POST"){
                set(CURLOPT_POST,1L);
                set(CURLOPT_POSTFIELDSIZE_LARGE,src.size);
            }else{
                set(CURLOPT_UPLOAD,1L);
                set(CURLOPT_INFILESIZE_LARGE,src.size);
            }
            set(CURLOPT_READFUNCTION,UploadFile::read);
            set(CURLOPT_READDATA,src.fp.get());
            set(CURLOPT_SEEKFUNCTION,UploadFile::seek);
            set(CURLOPT_SEEKDATA,src.fp.get());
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
    Value run(string dest="",string upload="",Args parts=nullptr,bool replace=true,
              const Fields* conditions=nullptr){
        attempts=0;
        fileResponse=!dest.empty();
        for(;;){
            ++attempts;
            prepare(upload,parts,conditions);
            if(!dest.empty()) file=make_unique<Output>(dest);
            auto c=curl_easy_perform(easy);
            auto output=std::move(file);
            if(attempts>retries||(method!="GET"&&method!="HEAD")||!transient(c)){
                finish(c);
                if(range.count) range.validate(status,received,total);
                // キャッシュの更新は完全な200応答だけ。204や206でも旧版を保つ。
                bool save=conditions?status==200:(status>=200&&status<300);
                if(range.count) save=status==206||(range.resume()&&status==200);
                if(output&&save){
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
static void initCurl(){
    static auto init=curl_global_init(CURL_GLOBAL_DEFAULT);
    ok(init);
}
static Value makeSession(string allowedReadUrl = {}){
    initCurl();
    auto s=make_unique<Session>();
    check(s->easy&&s->multi,"初期化失敗");
    s->allowedReadUrl = std::move(allowedReadUrl);
    return sessions.add(std::move(s));
}
static Value create(int,Args){return makeSession();}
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
    auto& s=idle(a);
    check(s.allowedReadUrl.empty() || !a[1].boolean,"読取限定セッションでは転送を追従できません");
    s.follow=a[1].boolean;
    return yes();
}
static Value lowSpeed(int,Args a){
    auto& s=idle(a);
    int speed=integer(a[1]),seconds=integer(a[2],0,3600);
    check((speed==0)==(seconds==0),"低速判定は両方正または両方0です");
    s.minSpeed=speed;s.speedWindow=seconds;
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
static string formData(const Value& pairs,size_t limit=string::npos){
    string r;
    for(int i=0;i<len(pairs);++i){
        auto& row=at(pairs,i);
        check(len(row)==2,"名前と値が必要です");
        auto name=str(at(row,0)),value=scalar(at(row,1));
        check(name.size()<=limit&&value.size()<=limit,"URL長上限");
        if(i) r+="&";
        r+=encode(name)+"="+encode(value);
        check(r.size()<=limit,"URL長上限");
    }
    return r;
}
static Value form(int,Args a){return textValue(formData(a[0]));}
static string httpUrl(const Value& value){
    auto u=clean(value),l=lower(u);
    check(l.rfind("http://",0)==0||l.rfind("https://",0)==0,"HTTP(S) URLが必要です");
    return u;
}
static void validateHttpUrl(const string& url){
    initCurl();
    constexpr size_t limit=1024*1024;
    auto authority=url.find(':')+3;
    check(url.size()<=limit&&authority<url.size()&&url.find_first_of("/?#",authority)!=authority&&
          url.find_first_of(" \t\\")==string::npos,"URLが不正です");
    unique_ptr<CURLU,decltype(&curl_url_cleanup)> parsed(curl_url(),curl_url_cleanup);
    check(parsed&&curl_url_set(parsed.get(),CURLUPART_URL,url.c_str(),CURLU_DISALLOW_USER)==CURLUE_OK,
          "URLが不正です");
}
static Value readSession(int,Args a) {
    auto url=httpUrl(a[0]);
    validateHttpUrl(url);
    check(url.find('#') == string::npos,"許可URLにフラグメントは使えません");
    return makeSession(std::move(url));
}
static Value addQuery(int,Args a){
    constexpr size_t limit=1024*1024;
    auto url=httpUrl(a[0]);
    validateHttpUrl(url);
    // 既存の符号化とフラグメントを変えず、# の手前にだけ追加する。
    auto suffix=formData(a[1],limit-url.size());
    if(!suffix.empty()){
        auto end=min(url.size(),url.find('#')),query=url.find('?');
        if(query>=end) suffix.insert(0,"?");
        else if(url[end-1]!='&'&&query!=end-1) suffix.insert(0,"&");
        check(suffix.size()<=limit-url.size(),"URL長上限");
        url.insert(end,suffix);
    }
    return textValue(url);
}

// Invalidate the previous response even if argument conversion fails.
template<Value(*fn)(int,Args)> static Value fresh(int n,Args a){
    auto& s=idle(a);
    s.stream=s.ready=s.fileResponse=false;
    s.range={};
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
    auto u=httpUrl(url);
    for(char& c:method) if(c>='a'&&c<='z') c-='a'-'A';
    if (!s.allowedReadUrl.empty()) {
        // すべての転送入口がここを通る。ネットワーク・ファイル操作より先に拒否する。
        check((method=="GET" || method=="HEAD") && u==s.allowedReadUrl && !s.follow,
              "この読取限定セッションでは許可されていない要求です");
    }
    check((method!="GET"&&method!="HEAD")||body.empty(),"GET/HEAD本文は使用不可");
    s.method=method;s.url=u;s.data=std::move(body);
    return s;
}
static Value request(int,Args a){return beginRequest(a,token(a[1]),a[2],payload(a[3])).run();}
static Value getUrl(int,Args a){return beginRequest(a,"GET",a[1]).run();}
static bool conflicts(const string& name){
    auto k=lower(name);
    return k=="if-none-match"||k=="if-modified-since"||k=="if-match"||
           k=="if-unmodified-since"||k=="if-range"||k=="range";
}
static void checkRequestHeaders(const Session& s,bool range){
    check(!s.follow,range?"範囲要求では転送追従不可":"条件付き取得では転送追従不可");
    auto valid=[range](const string& name){
        return !conflicts(name)&&(!range||lower(name)!="accept-encoding");
    };
    for(auto& h:s.defaults) check(valid(h.first),"条件・範囲ヘッダと併用できません");
    check(s.auth!="key"||valid(s.key),"条件・範囲ヘッダと併用できません");
}
static bool validTag(const string& etag,bool weak){
    size_t i=weak&&etag.rfind("W/",0)==0?2:0;
    return etag.size()>=i+2&&etag[i]=='"'&&etag.back()=='"'&&
           etag.find_first_of("\" \t",i+1)==etag.size()-1;
}
template<bool save> static Value rangeGet(int,Args a){
    auto& s=beginRequest(a,"GET",a[1]);
    checkRequestHeaders(s,true);
    string path=save?str(a[2]):"";
    check(!save||!path.empty(),"保存先が必要です");
    s.range.start=integer(a[save?3:2]);
    s.range.count=integer(a[save?4:3],1,int(s.limit));
    return s.run(path);
}
static Value resumeDownload(int,Args a){
    auto& s=beginRequest(a,"GET",a[1]);
    checkRequestHeaders(s,true);
    auto path=str(a[2]),etag=clean(a[3]);
    check(validTag(etag,false),"再開には強いETagが必要です");
    auto name=fs::u8path(path);
    error_code ec;
    check(fs::is_regular_file(fs::symlink_status(name,ec)),"再開元は通常ファイルにしてください");
    auto size=fs::file_size(name,ec);
    check(!ec&&size>0&&size<s.limit,"再開元のサイズが範囲外です");
    s.range={size_t(size),s.limit-size_t(size),etag,path};
    return s.run(path);
}
template<bool save> static Value conditionalGet(int,Args a){
    auto& s=beginRequest(a,"GET",a[1]);
    string path=save?str(a[2]):"";
    check(!save||!path.empty(),"保存先が必要です");
    const auto& pair=a[save?3:2];
    check(len(pair)==2,"[ETag,Last-Modified] が必要です");
    auto etag=clean(at(pair,0)),date=clean(at(pair,1));
    checkRequestHeaders(s,false);
    Fields fields;
    if(!etag.empty()){
        // 単一の強いタグまたは弱いタグのみを許す。
        check(validTag(etag,true),"ETagが不正です");
        fields.emplace_back("If-None-Match",etag);
    }
    if(!date.empty()){
        check(curl_getdate(date.c_str(),nullptr)!=-1,"Last-Modifiedが不正です");
        fields.emplace_back("If-Modified-Since",date);
    }
    return s.run(path,"",nullptr,true,&fields);
}
static Value postUrl(int,Args a){return beginRequest(a,"POST",a[1],payload(a[2])).run();}
static Value multipart(int,Args a){return beginRequest(a,"POST",a[1]).run("","",a+2);}
template<bool replace> static Value transfer(int,Args a){
    auto path=str(a[2]);
    check(!path.empty(),"保存先が必要です");
    return beginRequest(a,"GET",a[1]).run(path,"",nullptr,replace);
}
template<bool post> static Value upload(int,Args a){
    auto path=str(a[2]);
    check(!path.empty(),"送信元が必要です");
    return beginRequest(a,post?"POST":"PUT",a[1]).run("",path);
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
static bool success(long status){return status>=200&&status<300;}
static Value isSuccess(int,Args a){return hajimu_bool(success(response(a).status));}
static string parseType(string value,bool pattern){
    value=lower(trim(value));
    auto slash=value.find('/');
    check(slash!=string::npos&&isToken(value.substr(0,slash))&&isToken(value.substr(slash+1)),
          "メディア型は type/subtype で指定してください");
    if(value.find('*')!=string::npos){
        auto sub=value.substr(slash+1);
        bool suffix=sub.size()>2&&sub.rfind("*+",0)==0&&sub.find('*',1)==string::npos;
        check(pattern&&value.find('*')==slash+1&&(sub=="*"||suffix),
              "メディア型のワイルドカードが不正です");
    }
    return value;
}
static string responseType(const Session& s){
    auto value=singleHeader(s.received,"content-type");
    return value.empty()?"":parseType(value.substr(0,value.find(';')),false);
}
static Value mediaType(int,Args a){return textValue(responseType(response(a)));}
static bool typeMatches(const string& type,const string& pattern){
    auto star=pattern.find('*');
    if(star==string::npos) return type==pattern;
    size_t suffix=pattern.size()-star-1;
    return type.size()>star+suffix&&type.compare(0,star,pattern,0,star)==0&&
           type.compare(type.size()-suffix,suffix,pattern,star+1,suffix)==0;
}
static Value checkResponse(int,Args a){
    auto& s=response(a);
    int count=len(a[1]);
    check(count<=500,"許可ステータスが多すぎます");
    bool match=count==0&&success(s.status);
    for(int i=0;i<count;++i) if(integer(at(a[1],i),100,599)==s.status) match=true;
    auto expected=str(a[2]);
    if(!expected.empty()) expected=parseType(expected,true);
    check(match,"想定外のHTTPステータス: "+to_string(s.status));
    if(!expected.empty()) check(typeMatches(responseType(s),expected),"応答のメディア型が一致しません");
    return yes();
}
static Session& buffered(Args a){
    auto& s=response(a);
    check(s.ready&&!s.stream&&!s.fileResponse&&s.method!="HEAD"&&s.status!=204&&
          s.status!=205&&s.status!=304,"保持された本文がありません");
    return s;
}
static Value byteSlice(int,Args a){
    auto& data=buffered(a).body;
    size_t start=integer(a[1]),size=integer(a[2],0,1048576);
    check(start<=data.size(),"開始位置が本文の範囲外です");
    return arrayOf(data.substr(start,size));
}
static Value saveBody(int,Args a){
    auto& s=buffered(a);
    check(success(s.status),"成功応答だけを保存できます");
    auto path=str(a[1]);
    check(!path.empty()&&a[2].type==VALUE_BOOL,"保存先と上書きの真偽値が必要です");
    // 通信済みの本文を再利用し、検証が終わるまで保存先を変更しない。
    Output out(path);
    out.append(s.body.data(),s.body.size());
    return out.finish(a[2].boolean);
}
static Value effective(int,Args a){return textValue(response(a).effective);}
static Value sizeOf(int,Args a){return hajimu_number(response(a).total);}
static Value attempts(int,Args a){return hajimu_number(session(a).attempts);}
static Value contentRange(int,Args a){
    auto value=singleHeader(response(a).received,"content-range");
    if(value.empty()) return hajimu_array();
    ContentRange r(value);
    auto out=hajimu_array();
    hajimu_array_push(&out,r.unsatisfied?hajimu_null():hajimu_number(double(r.first)));
    hajimu_array_push(&out,r.unsatisfied?hajimu_null():hajimu_number(double(r.last)));
    hajimu_array_push(&out,hajimu_number(double(r.size)));
    return out;
}
static Value transferInfo(int,Args a){
    auto& s=session(a);
    check(s.ready,"完了した応答がありません");
    curl_off_t elapsed=0,first=0,down=0,up=0;
    long redirects=0;
    ok(curl_easy_getinfo(s.easy,CURLINFO_TOTAL_TIME_T,&elapsed));
    ok(curl_easy_getinfo(s.easy,CURLINFO_STARTTRANSFER_TIME_T,&first));
    ok(curl_easy_getinfo(s.easy,CURLINFO_SIZE_DOWNLOAD_T,&down));
    ok(curl_easy_getinfo(s.easy,CURLINFO_SIZE_UPLOAD_T,&up));
    ok(curl_easy_getinfo(s.easy,CURLINFO_REDIRECT_COUNT,&redirects));
    auto out=hajimu_array();
    for(double v:{elapsed/1000.0,first/1000.0,double(down),double(up),double(redirects)})
        hajimu_array_push(&out,hajimu_number(v));
    return out;
}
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
static Value validators(int,Args a){
    auto& s=response(a);
    auto out=hajimu_array();
    hajimu_array_push(&out,textValue(s.header("etag")));
    hajimu_array_push(&out,textValue(s.header("last-modified")));
    return out;
}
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
    API("読取限定セッション","read_only_session",readSession,1),
    API("ヘッダ設定","set_header",setHeader,3), API("認証","auth",authenticate,4),
    API("再試行","retry",retry,3), API("タイムアウト","timeout",timeoutMs,3),
    API("低速制限","low_speed",lowSpeed,3), API("転送情報","transfer_info",transferInfo,1),
    API("範囲取得","get_range",fresh<rangeGet<false>>,4),
    API("範囲ダウンロード","download_range",fresh<rangeGet<true>>,5),
    API("再開ダウンロード","resume_download",fresh<resumeDownload>,4),
    API("範囲情報","content_range",contentRange,1),
    API("転送追従","follow",redirects,2), API("受信上限","limit",maxSize,2),
    API("クッキー一覧","cookies",cookies,1), API("クッキー追加","add_cookie",addCookie,2),
    API("クッキー消去","clear_cookies",clearCookies,1),
    API("URL符号化","url_encode",escapeUrl,1), API("フォーム","form",form,1),
    API("クエリ追加","add_query",addQuery,2), API("検証子","validators",validators,1),
    API("条件付き取得","get_conditional",fresh<conditionalGet<false>>,3),
    API("条件付きダウンロード","download_conditional",fresh<conditionalGet<true>>,4),
    API("要求","request",fresh<request>,4), API("取得","get",fresh<getUrl>,2), API("送信","post",fresh<postUrl>,3),
    API("複合送信","multipart",fresh<multipart>,3),
    API("ダウンロード","download",fresh<transfer<true>>,3), API("アップロード","upload",fresh<upload<false>>,3),
    API("ファイル送信","post_file",fresh<upload<true>>,3), API("本文保存","save_body",saveBody,3),
    API("部分バイト列","byte_slice",byteSlice,3), API("成功","is_success",isSuccess,1),
    API("メディア型","media_type",mediaType,1), API("応答確認","check_response",checkResponse,3),
    API("新規ダウンロード","download_new",fresh<transfer<false>>,3),
    API("ストリーム開始","stream_open",fresh<start>,2), API("ストリーム読取","stream_read",chunk,2),
    API("ストリーム中止","stream_cancel",cancel,1), API("状態","status",code,1),
    API("最終URL","effective_url",effective,1), API("受信量","size",sizeOf,1),
    API("試行回数","attempts",attempts,1), API("本文","body",body,1),
    API("バイト列","bytes",bytes,1), API("ヘッダ","header",header,2),
    API("ヘッダ値一覧","header_values",headerValues,2), API("ヘッダ一覧","headers",headers,1))
