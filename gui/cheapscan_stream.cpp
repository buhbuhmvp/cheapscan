// ============================================================================
//  CheapScan Stream  -  CopperSpice 2.1 live sub-$15 scanner
//
//  Why this file exists: the CLI answers "is this a good business at a good
//  price". This answers a different question - "what is moving under $15 right
//  now", continuously. The universe comes from the Nasdaq screener, quotes come
//  from Yahoo's v7 batch endpoint (one request per 15 symbols, not 15 requests),
//  and the batch rotates so the whole universe is covered on a fixed cadence.
//
//  Design constraints that shaped it:
//    * Networking runs on one worker thread; the GUI never blocks. Results are
//      published into a mutex-guarded snapshot that a QTimer polls - no cross
//      thread signals, which CopperSpice makes awkward.
//    * One curl handle per thread, cookies kept alive so the Yahoo crumb sticks.
//    * No moc, no CS_OBJECT: every connection here is a lambda with an explicit
//      receiver, which is the only form this build supports.
//
//  Not investment advice. A stream shows you what is trading; it does not tell
//  you what a business is worth.
// ============================================================================

#define NOMINMAX
#include <memory>
#include <mutex>
#include <atomic>
#include <deque>
#include <cstdarg>

#include <curl/curl.h>
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <functional>
#include <iomanip>
#include <iostream>
#include <map>
#include <optional>
#include <regex>
#include <set>
#include <sstream>
#include <string>
#include <thread>
#ifdef _WIN32
#include <windows.h>
#endif
#include <vector>

// ============================================================================
//  minimal JSON  -  enough for the APIs used, no external dependency
// ============================================================================

namespace json {

enum class T { Null, Bool, Num, Str, Arr, Obj };

struct V;
using Obj = std::map<std::string, V>;
using Arr = std::vector<V>;

struct V {
    T t = T::Null;
    bool b = false;
    double n = 0.0;
    std::string s;
    std::shared_ptr<Arr> a;
    std::shared_ptr<Obj> o;

    V() = default;
    static V null() { return V(); }
    static V boolean(bool x) { V v; v.t = T::Bool; v.b = x; return v; }
    static V number(double x) { V v; v.t = T::Num; v.n = x; return v; }
    static V str(std::string x) { V v; v.t = T::Str; v.s = std::move(x); return v; }
    static V arr() { V v; v.t = T::Arr; v.a = std::make_shared<Arr>(); return v; }
    static V obj() { V v; v.t = T::Obj; v.o = std::make_shared<Obj>(); return v; }

    bool isObj() const { return t == T::Obj; }
    bool isArr() const { return t == T::Arr; }
    bool isStr() const { return t == T::Str; }
    bool isNum() const { return t == T::Num; }

    // safe accessors - a missing path returns a null V, never throws
    const V& operator[](const std::string& k) const {
        static V empty;
        if (!isObj() || !o) return empty;
        auto it = o->find(k);
        return it == o->end() ? empty : it->second;
    }
    const V& operator[](size_t i) const {
        static V empty;
        if (!isArr() || !a || i >= a->size()) return empty;
        return (*a)[i];
    }
    size_t size() const {
        if (isArr() && a) return a->size();
        if (isObj() && o) return o->size();
        return 0;
    }
    // number or null; API fields are sometimes strings
    bool num(double& out) const {
        if (t == T::Num) { out = n; return true; }
        if (t == T::Str && !s.empty() && s != "N/A" && s != "-") {
            char* end = nullptr;
            double d = std::strtod(s.c_str(), &end);
            if (end && *end == '\0') { out = d; return true; }
        }
        return false;
    }
    std::string text() const {
        if (t == T::Str) return s;
        if (t == T::Num) { std::ostringstream o; o << n; return o.str(); }
        return {};
    }
};

struct Parser {
    const char* p;
    const char* e;
    explicit Parser(const std::string& s) : p(s.data()), e(s.data() + s.size()) {}

    void ws() { while (p < e && (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r')) ++p; }

    bool lit(const char* w) {
        size_t n = std::strlen(w);
        if (static_cast<size_t>(e - p) < n) return false;
        if (std::strncmp(p, w, n) != 0) return false;
        p += n;
        return true;
    }

    std::string str() {
        std::string out;
        if (p >= e || *p != '"') return out;
        ++p;
        while (p < e && *p != '"') {
            if (*p == '\\' && p + 1 < e) {
                ++p;
                switch (*p) {
                    case 'n': out += '\n'; break;
                    case 't': out += '\t'; break;
                    case 'r': out += '\r'; break;
                    case 'b': out += '\b'; break;
                    case 'f': out += '\f'; break;
                    case 'u': {
                        // keep it simple: decode BMP, no surrogate pairs needed here
                        if (p + 4 < e) {
                            unsigned cp = 0;
                            for (int i = 1; i <= 4; ++i) {
                                char c = p[i];
                                cp <<= 4;
                                if (c >= '0' && c <= '9') cp |= c - '0';
                                else if (c >= 'a' && c <= 'f') cp |= c - 'a' + 10;
                                else if (c >= 'A' && c <= 'F') cp |= c - 'A' + 10;
                            }
                            p += 4;
                            if (cp < 0x80) out += static_cast<char>(cp);
                            else if (cp < 0x800) {
                                out += static_cast<char>(0xC0 | (cp >> 6));
                                out += static_cast<char>(0x80 | (cp & 0x3F));
                            } else {
                                out += static_cast<char>(0xE0 | (cp >> 12));
                                out += static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
                                out += static_cast<char>(0x80 | (cp & 0x3F));
                            }
                        }
                        break;
                    }
                    default: out += *p; break;
                }
                ++p;
            } else {
                out += *p++;
            }
        }
        if (p < e && *p == '"') ++p;
        return out;
    }

    V value(int depth = 0) {
        if (depth > 200) return V::null();
        ws();
        if (p >= e) return V::null();
        char c = *p;
        if (c == '{') {
            ++p;
            V v = V::obj();
            ws();
            if (p < e && *p == '}') { ++p; return v; }
            while (p < e) {
                ws();
                if (p < e && *p == '}') { ++p; break; }
                std::string k = str();
                ws();
                if (p < e && *p == ':') ++p;
                V child = value(depth + 1);
                (*v.o)[k] = child;
                ws();
                if (p < e && *p == ',') { ++p; continue; }
                if (p < e && *p == '}') { ++p; break; }
                if (p >= e) break;
                ++p;   // tolerate junk
            }
            return v;
        }
        if (c == '[') {
            ++p;
            V v = V::arr();
            ws();
            if (p < e && *p == ']') { ++p; return v; }
            while (p < e) {
                ws();
                if (p < e && *p == ']') { ++p; break; }
                v.a->push_back(value(depth + 1));
                ws();
                if (p < e && *p == ',') { ++p; continue; }
                if (p < e && *p == ']') { ++p; break; }
                if (p >= e) break;
                ++p;
            }
            return v;
        }
        if (c == '"') return V::str(str());
        if (lit("null")) return V::null();
        if (lit("true")) return V::boolean(true);
        if (lit("false")) return V::boolean(false);
        {
            const char* start = p;
            while (p < e && (std::isdigit(static_cast<unsigned char>(*p)) || *p == '-' ||
                             *p == '+' || *p == '.' || *p == 'e' || *p == 'E'))
                ++p;
            if (p > start) {
                std::string tok(start, p);
                try { return V::number(std::stod(tok)); } catch (...) { return V::null(); }
            }
        }
        ++p;
        return V::null();
    }
};

inline V parse(const std::string& s) {
    Parser p(s);
    return p.value();
}

}  // namespace json

// ============================================================================
//  HTTP  -  libcurl, browser UA mandatory
// ============================================================================

static const char* UA =
    "Mozilla/5.0 (Windows NT 10.0; Win64; x64) AppleWebKit/537.36 "
    "(KHTML, like Gecko) Chrome/131.0.0.0 Safari/537.36";

struct Http {
    CURL* h = nullptr;
    std::string ca_path;
    struct Mem { std::string data; };

    // curl returns error 77 ("Problem with the SSL CA cert") when it cannot locate a
    // trust store, and EVERY https call then fails while looking like a network error.
    // Resolve the bundle next to the exe first, then fall back to the usual locations.
    static std::string find_ca() {
        std::vector<std::string> cands;
#ifdef _WIN32
        char exe[MAX_PATH] = {0};
        if (GetModuleFileNameA(nullptr, exe, MAX_PATH)) {
            std::string p(exe);
            auto slash = p.find_last_of("\\/");
            if (slash != std::string::npos) {
                std::string dir = p.substr(0, slash);
                cands.push_back(dir + "\\ca-bundle.crt");
                cands.push_back(dir + "\\cacert.pem");
                cands.push_back(dir + "\\curl-ca-bundle.crt");
            }
        }
#endif
        cands.push_back("C:/msys64/mingw64/etc/ssl/certs/ca-bundle.crt");
        cands.push_back("C:/msys64/etc/ssl/certs/ca-bundle.crt");
        cands.push_back("/etc/ssl/certs/ca-certificates.crt");
        cands.push_back("/usr/local/etc/openssl/cert.pem");
        for (const auto& c : cands) {
            std::ifstream f(c, std::ios::binary);
            if (f.good()) return c;
        }
        return {};
    }

    Http() {
        h = curl_easy_init();
        ca_path = find_ca();
        // The Yahoo crumb handshake only works if the cookies set by fc.yahoo.com survive
        // to the next request. curl keeps cookies on the handle across curl_easy_reset,
        // but ONLY once the cookie engine is enabled - an empty COOKIEFILE string does
        // that. Without it every crumb request looks unauthorised.
        if (h) curl_easy_setopt(h, CURLOPT_COOKIEFILE, "");
    }
    ~Http() { if (h) curl_easy_cleanup(h); }

    static size_t write(char* d, size_t s, size_t n, void* u) {
        reinterpret_cast<Mem*>(u)->data.append(d, s * n);
        return s * n;
    }

    // Every source used here rejects a default library User-Agent. CNBC returns 403
    // outright without a browser UA, and Yahoo blocks the python/curl defaults. Do not
    // add an "Accept: application/json" header: Yahoo answers 406 to that.
    bool get(const std::string& url, std::string& out, long* status = nullptr,
             int timeout = 20, bool json_accept = false,
             const std::vector<std::string>& extra = std::vector<std::string>()) {
        if (!h) return false;
        Mem m;
        curl_easy_reset(h);
        curl_easy_setopt(h, CURLOPT_URL, url.c_str());
        curl_easy_setopt(h, CURLOPT_USERAGENT, UA);
        // Re-enable the cookie engine after every reset. curl_easy_reset restores options
        // to defaults, and whether COOKIEFILE survives is ambiguous in the docs - setting
        // it unconditionally is the only way to be sure the crumb session actually sticks.
        curl_easy_setopt(h, CURLOPT_COOKIEFILE, "");
        curl_easy_setopt(h, CURLOPT_WRITEFUNCTION, write);
        curl_easy_setopt(h, CURLOPT_WRITEDATA, &m);
        curl_easy_setopt(h, CURLOPT_TIMEOUT, static_cast<long>(timeout));
        curl_easy_setopt(h, CURLOPT_FOLLOWLOCATION, 1L);
        curl_easy_setopt(h, CURLOPT_NOSIGNAL, 1L);
        curl_easy_setopt(h, CURLOPT_ACCEPT_ENCODING, "");
        if (!ca_path.empty()) curl_easy_setopt(h, CURLOPT_CAINFO, ca_path.c_str());
        struct curl_slist* hdrs = nullptr;
        if (json_accept)
            hdrs = curl_slist_append(hdrs, "Accept: application/json");
        for (const auto& e : extra) hdrs = curl_slist_append(hdrs, e.c_str());
        if (hdrs) curl_easy_setopt(h, CURLOPT_HTTPHEADER, hdrs);
        CURLcode rc = curl_easy_perform(h);
        if (hdrs) curl_slist_free_all(hdrs);
        last_error = rc;
        long code = 0;
        curl_easy_getinfo(h, CURLINFO_RESPONSE_CODE, &code);
        if (status) *status = code;
        out = std::move(m.data);
        return rc == CURLE_OK && code >= 200 && code < 300;
    }

    CURLcode last_error = CURLE_OK;
    std::string error_text() const { return curl_easy_strerror(last_error); }
};

static std::string urlenc(const std::string& s) {
    std::string out;
    char buf[8];
    for (unsigned char c : s) {
        if (std::isalnum(c) || c == '-' || c == '_' || c == '.' || c == '~') out += c;
        else { std::snprintf(buf, sizeof buf, "%%%02X", c); out += buf; }
    }
    return out;
}

// ============================================================================
//  helpers
// ============================================================================

static std::string fmt_money(double v) {
    std::ostringstream o;
    char buf[64];
    double a = std::fabs(v);
    if (a >= 1e12) { std::snprintf(buf, sizeof buf, "%.2fT", v / 1e12); return buf; }
    if (a >= 1e9)  { std::snprintf(buf, sizeof buf, "%.2fB", v / 1e9);  return buf; }
    if (a >= 1e6)  { std::snprintf(buf, sizeof buf, "%.2fM", v / 1e6);  return buf; }
    if (a >= 1e3)  { std::snprintf(buf, sizeof buf, "%.1fk", v / 1e3);  return buf; }
    std::snprintf(buf, sizeof buf, "%.2f", v);
    return buf;
}

static std::string pct(double v, int d = 1) {
    char buf[32];
    std::snprintf(buf, sizeof buf, "%.*f%%", d, v);
    return buf;
}

// ============================================================================
//  CopperSpice
// ============================================================================

#include <QApplication>
#include <QMainWindow>
#include <QWidget>
#include <QVBoxLayout>
#include <QHBoxLayout>
#include <QGridLayout>
#include <QLabel>
#include <QLineEdit>
#include <QPushButton>
#include <QComboBox>
#include <QSpinBox>
#include <QDoubleSpinBox>
#include <QTableWidget>
#include <QTableWidgetItem>
#include <QHeaderView>
#include <QTimer>
#include <QSplitter>
#include <QGroupBox>
#include <QListWidget>
#include <QStatusBar>
#include <QFrame>
#include <QFont>
#include <QFile>
#include <QDir>
#include <QFileInfo>
#include <QCoreApplication>
#include <QDesktopWidget>
#include <QPalette>
#include <QColor>
#include <QStyle>
#include <QPixmap>
#include <QStringList>

static QString qs(const std::string &s) { return QString::fromUtf8(s.c_str()); }
static QString qs(const char *s) { return QString::fromUtf8(s); }

static long long nowSec()
{
   return (long long)std::chrono::duration_cast<std::chrono::seconds>(
             std::chrono::system_clock::now().time_since_epoch()).count();
}
static void sleepMs(int ms) { std::this_thread::sleep_for(std::chrono::milliseconds(ms)); }


static bool junkName(const std::string &name)
{
   std::string low = name;
   for (auto &c : low) c = (char)std::tolower((unsigned char)c);
   return low.find("warrant") != std::string::npos || low.find("right") != std::string::npos ||
          low.find("unit") != std::string::npos || low.find("notes") != std::string::npos ||
          low.find("preferred") != std::string::npos || low.find("depositary") != std::string::npos;
}

// ============================================================================
//  model
// ============================================================================

struct Row {
   std::string sym, name, sector;
   double price = 0, chg = 0, chgPct = 0, vol = 0, mcap = 0;
   double dayHi = 0, dayLo = 0, hi52 = 0, lo52 = 0, prev = 0;
   long long seen = 0;
   bool live = false;
};

struct View {
   std::map<std::string, Row> rows;
   std::vector<std::string> universe;     // filtered, volume-sorted
   std::vector<std::string> batch;        // what the table shows (pins + rotation)
   std::vector<std::string> pins;
   std::vector<std::pair<std::string, std::string>> search;   // symbol, name
   std::string status = "starting";
   std::string error;
   std::string query;
   int batchIndex = 0, batchCount = 0;
   long long lastQuote = 0, universeAt = 0;
   bool searchDone = false;
   bool paused = false;
   int interval = 10;
   double maxPrice = 15.0;
   double minVol = 200000;
};

// ============================================================================
//  engine  -  one worker thread, one curl handle, published snapshots
// ============================================================================

class Engine {
 public:
   Engine() = default;
   ~Engine() { stop(); }

   void start()
   {
      std::lock_guard<std::mutex> lk(m_mu);
      if (m_running) return;
      m_quit = false;
      m_running = true;
      m_th = std::thread([this]() { this->run(); });
   }

   void stop()
   {
      {
         std::lock_guard<std::mutex> lk(m_mu);
         if (!m_running) return;
         m_quit = true;
      }
      if (m_th.joinable()) m_th.join();
      m_running = false;
   }

   void setFilters(double maxPrice, double minVol, int interval)
   {
      std::lock_guard<std::mutex> lk(m_mu);
      bool changed = (maxPrice != m_v.maxPrice) || (minVol != m_v.minVol);
      m_v.maxPrice = maxPrice;
      m_v.minVol = minVol;
      m_v.interval = interval < 3 ? 3 : interval;
      if (changed) m_needUniverse = true;
   }

   void setPaused(bool p) { std::lock_guard<std::mutex> lk(m_mu); m_v.paused = p; m_paused = p; }

   void requestSearch(const std::string &q)
   {
      std::lock_guard<std::mutex> lk(m_mu);
      m_query = q;
      m_hasQuery = true;
      m_v.searchDone = false;
      m_v.query = q;
   }

   void pin(const std::string &sym)
   {
      std::lock_guard<std::mutex> lk(m_mu);
      for (const auto &p : m_v.pins) if (p == sym) return;
      m_v.pins.insert(m_v.pins.begin(), sym);
      m_dirtyBatch = true;
   }

   void unpin(const std::string &sym)
   {
      std::lock_guard<std::mutex> lk(m_mu);
      for (size_t i = 0; i < m_v.pins.size(); ++i) {
         if (m_v.pins[i] == sym) { m_v.pins.erase(m_v.pins.begin() + (long)i); m_dirtyBatch = true; return; }
      }
   }

   void refreshUniverse() { std::lock_guard<std::mutex> lk(m_mu); m_needUniverse = true; }

   View view() { std::lock_guard<std::mutex> lk(m_mu); return m_v; }

   bool waitFirstBatch(int ms)
   {
      const long long end = nowSec() + ms / 1000 + 1;
      while (nowSec() <= end) {
         { std::lock_guard<std::mutex> lk(m_mu); if (!m_v.batch.empty() && m_v.lastQuote > 0) return true; }
         sleepMs(120);
      }
      return false;
   }

 private:
   // ---------------------------------------------------------------- network
   bool handshake(Http &http)
   {
      std::string body;
      long st = 0;
      http.get("https://fc.yahoo.com", body, &st, 15);          // 404 on purpose: it sets the cookie
      if (!http.get("https://query1.finance.yahoo.com/v1/test/getcrumb", body, &st, 15)) return false;
      if (body.empty() || body.find('{') != std::string::npos || body.size() > 40) return false;
      m_crumb = body;
      return true;
   }

   bool fetchUniverse(Http &http)
   {
      const double maxP = m_v.maxPrice;
      const double minV = m_v.minVol;

      std::string body;
      long st = 0;
      const std::vector<std::string> hdrs = {
         "Accept: application/json, text/plain, */*",
         "Origin: https://www.nasdaq.com",
         "Referer: https://www.nasdaq.com/"
      };
      const std::string url =
         "https://api.nasdaq.com/api/screener/stocks?tableonly=true&limit=25000&offset=0&download=true";
      if (!http.get(url, body, &st, 40, false, hdrs)) {
         std::lock_guard<std::mutex> lk(m_mu);
         m_v.error = "universe: HTTP " + std::to_string(st);
         return false;
      }
      json::V root = json::parse(body);
      const json::V &rows = root["data"]["rows"];
      if (!rows.isArr() || rows.size() == 0) {
         std::lock_guard<std::mutex> lk(m_mu);
         m_v.error = "universe: empty payload (" + std::to_string(body.size()) + " bytes)";
         return false;
      }

      struct Cand { std::string sym, name, sector; double price, vol; };
      std::vector<Cand> cands;
      cands.reserve(rows.size());
      for (size_t i = 0; i < rows.size(); ++i) {
         const json::V &r = rows[i];
         std::string sym = r["symbol"].text();
         if (sym.empty() || sym.size() > 5) continue;
         bool okSym = true;
         for (char c : sym) if (!(std::isupper((unsigned char)c))) { okSym = false; break; }
         if (!okSym) continue;                       // drops warrants ($), units (.), preferred (-)

         std::string name = r["name"].text();
         if (junkName(name)) continue;

         std::string px = r["lastsale"].text();
         for (auto &c : px) if (c == '$' || c == ',') c = ' ';
         double price = 0;
         try { price = std::stod(px); } catch (...) { continue; }
         if (price < 0.30 || price > maxP) continue;

         std::string vs = r["volume"].text();
         for (auto &c : vs) if (c == ',') c = ' ';
         double vol = 0;
         try { vol = std::stod(vs); } catch (...) { vol = 0; }
         if (vol < minV) continue;

         cands.push_back({sym, name, r["sector"].text(), price, vol});
      }

      std::sort(cands.begin(), cands.end(), [](const Cand &a, const Cand &b) { return a.vol > b.vol; });
      if (cands.size() > 600) cands.resize(600);

      std::lock_guard<std::mutex> lk(m_mu);
      m_v.universe.clear();
      m_v.rows.clear();
      for (const auto &c : cands) {
         m_v.universe.push_back(c.sym);
         Row r;
         r.sym = c.sym;
         r.name = c.name;
         r.sector = c.sector;
         r.price = c.price;
         r.vol = c.vol;
         m_v.rows[c.sym] = r;
      }
      m_v.universeAt = nowSec();
      m_v.batchIndex = 0;
      m_v.batchCount = (int)((m_v.universe.size() + 14) / 15);
      m_v.error.clear();
      m_dirtyBatch = true;
      return true;
   }

   bool fetchQuotes(Http &http, const std::vector<std::string> &syms)
   {
      if (syms.empty()) return false;
      std::string joined;
      for (size_t i = 0; i < syms.size(); ++i) { if (i) joined += ","; joined += syms[i]; }
      const std::string url = "https://query1.finance.yahoo.com/v7/finance/quote?symbols=" + joined +
                              "&crumb=" + m_crumb;
      std::string body;
      long st = 0;
      if (!http.get(url, body, &st, 25)) {
         if (st == 401) { m_crumb.clear(); handshake(http); }   // crumb expired -> one retry next tick
         std::lock_guard<std::mutex> lk(m_mu);
         m_v.error = "quotes: HTTP " + std::to_string(st);
         return false;
      }
      json::V root = json::parse(body);
      const json::V &res = root["quoteResponse"]["result"];
      if (!res.isArr()) {
         std::lock_guard<std::mutex> lk(m_mu);
         m_v.error = "quotes: no result array";
         return false;
      }
      std::lock_guard<std::mutex> lk(m_mu);
      for (size_t i = 0; i < res.size(); ++i) {
         const json::V &q = res[i];
         const std::string sym = q["symbol"].text();
         if (sym.empty()) continue;
         Row &r = m_v.rows[sym];
         r.sym = sym;
         std::string nm = q["shortName"].text();
         if (nm.empty()) nm = q["longName"].text();
         if (!nm.empty()) r.name = nm;
         q["regularMarketPrice"].num(r.price);
         q["regularMarketChange"].num(r.chg);
         q["regularMarketChangePercent"].num(r.chgPct);
         q["regularMarketVolume"].num(r.vol);
         q["marketCap"].num(r.mcap);
         q["regularMarketDayHigh"].num(r.dayHi);
         q["regularMarketDayLow"].num(r.dayLo);
         q["fiftyTwoWeekHigh"].num(r.hi52);
         q["fiftyTwoWeekLow"].num(r.lo52);
         q["regularMarketPreviousClose"].num(r.prev);
         r.seen = nowSec();
         r.live = true;
      }
      m_v.lastQuote = nowSec();
      m_v.error.clear();
      return true;
   }

   void doSearch(Http &http)
   {
      std::string q;
      { std::lock_guard<std::mutex> lk(m_mu); q = m_query; }
      std::string url = "https://query1.finance.yahoo.com/v1/finance/search?quotesCount=12&newsCount=0&q=" + urlenc(q);
      std::string body;
      long st = 0;
      std::vector<std::pair<std::string, std::string>> out;
      if (http.get(url, body, &st, 20) && !body.empty()) {
         json::V root = json::parse(body);
         const json::V &quotes = root["quotes"];
         for (size_t i = 0; i < quotes.size(); ++i) {
            const json::V &qq = quotes[i];
            std::string sym = qq["symbol"].text();
            std::string type = qq["quoteType"].text();
            std::string name = qq["shortname"].text();
            if (name.empty()) name = qq["longname"].text();
            if (sym.empty()) continue;
            if (!type.empty() && type != "EQUITY" && type != "ETF") continue;
            const std::string lbl = name.empty() ? sym : name;
            if (junkName(lbl)) continue;
            out.push_back({sym, name.empty() ? sym : name});
         }
      }
      std::lock_guard<std::mutex> lk(m_mu);
      m_v.search = out;
      m_v.searchDone = true;
      m_hasQuery = false;
   }

   // ---------------------------------------------------------------- rotation
   void buildBatch()
   {
      std::lock_guard<std::mutex> lk(m_mu);
      std::vector<std::string> b = m_v.pins;
      if (!m_v.universe.empty()) {
         const int n = (int)m_v.universe.size();
         int start = (m_v.batchIndex * 15) % n;
         int scanned = 0, added = 0;
         while (added < 15 && scanned < n) {
            const std::string &s = m_v.universe[(size_t)((start + scanned) % n)];
            ++scanned;
            bool pinned = false;
            for (const auto &x : m_v.pins) if (x == s) { pinned = true; break; }
            if (pinned) continue;                     // pins already sit at the top
            b.push_back(s);
            ++added;
         }
         m_v.batchIndex = (m_v.batchIndex + 1) % (m_v.batchCount > 0 ? m_v.batchCount : 1);
      }
      m_v.batch = b;
      m_dirtyBatch = false;
   }

   void run()
   {
      Http http;
      bool haveCrumb = handshake(http);
      long long nextTick = 0;
      long long lastUniverse = 0;

      for (;;) {
         bool quit, needU, hasQ, paused;
         std::string q;
         int interval;
         {
            std::lock_guard<std::mutex> lk(m_mu);
            quit = m_quit; needU = m_needUniverse; hasQ = m_hasQuery; paused = m_v.paused;
            q = m_query; interval = m_v.interval;
         }
         if (quit) break;

         if (!haveCrumb) haveCrumb = handshake(http);

         if (needU || lastUniverse == 0 || nowSec() - lastUniverse > 1800) {
            { std::lock_guard<std::mutex> lk(m_mu); m_v.status = "loading universe"; }
            const bool ok = fetchUniverse(http);
            lastUniverse = nowSec();
            std::lock_guard<std::mutex> lk(m_mu);
            m_needUniverse = false;
            if (ok) {
               m_v.status = "universe ready";
               m_dirtyBatch = true;
            }
            nextTick = 0;
         }

         if (hasQ) doSearch(http);

         const long long t = nowSec();
         if (!paused && t >= nextTick && !m_v.universe.empty()) {
            buildBatch();
            std::vector<std::string> syms;
            { std::lock_guard<std::mutex> lk(m_mu); syms = m_v.batch; }
            { std::lock_guard<std::mutex> lk(m_mu); m_v.status = "quoting " + std::to_string(syms.size()) + " symbols"; }
            fetchQuotes(http, syms);
            nextTick = nowSec() + interval;
         }

         {
            std::lock_guard<std::mutex> lk(m_mu);
            if (!m_v.paused && m_v.lastQuote > 0) {
               const long long left = nextTick - nowSec();
               m_v.status = "batch " + std::to_string(m_v.batchIndex > 0 ? m_v.batchIndex : m_v.batchCount) +
                            "/" + std::to_string(m_v.batchCount) + "  ·  " +
                            std::to_string(m_v.batch.size()) + " symbols  ·  next in " +
                            std::to_string(left > 0 ? left : 0) + "s";
            }
         }
         sleepMs(120);
      }
      std::lock_guard<std::mutex> lk(m_mu);
      m_v.status = "stopped";
   }

   std::mutex m_mu;
   View m_v;
   std::thread m_th;
   std::atomic<bool> m_quit{false};
   bool m_running = false;
   bool m_paused = false;
   bool m_autoSelected = false;
   bool m_needUniverse = true;
   bool m_dirtyBatch = true;
   bool m_hasQuery = false;
   std::string m_query;
   std::string m_crumb;
};


// ============================================================================
//  export  -  XLSX and PDF written by hand, because the app ships as one exe
//
//  Both formats look forbidding and are not. An .xlsx is a ZIP of XML parts; a
//  .pdf is a header, a few indirect objects and a cross-reference table. Neither
//  needs a library, and pulling one in would mean shipping DLLs beside an exe
//  that currently needs nothing but its own runtime.
// ============================================================================

static std::string isoNow()
{
   std::time_t t = std::time(nullptr);
   std::tm tm{};
#ifdef _WIN32
   localtime_s(&tm, &t);
#else
   localtime_r(&t, &tm);
#endif
   char buf[32];
   std::strftime(buf, sizeof buf, "%Y-%m-%d %H:%M:%S", &tm);
   return buf;
}

static std::string stampForFile()
{
   std::time_t t = std::time(nullptr);
   std::tm tm{};
#ifdef _WIN32
   localtime_s(&tm, &t);
#else
   localtime_r(&t, &tm);
#endif
   char buf[32];
   std::strftime(buf, sizeof buf, "%Y-%m-%d_%H%M", &tm);
   return buf;
}

static std::string xmlEsc(const std::string &in)
{
   std::string o;
   for (unsigned char c : in) {
      switch (c) {
         case '&': o += "&amp;"; break;
         case '<': o += "&lt;"; break;
         case '>': o += "&gt;"; break;
         case '"': o += "&quot;"; break;
         case '\'': o += "&apos;"; break;
         default:
            if (c >= 0x20 && c < 0x7f) o += (char)c;
            else if (c == '\t') o += ' ';
            break;            // non-ASCII dropped: the sheet stays valid, the name loses an accent
      }
   }
   return o;
}

// ------------------------------------------------------------------ zip (stored)
static uint32_t crcTable[256];
static bool crcReady = false;

static void crcInit()
{
   if (crcReady) return;
   for (uint32_t i = 0; i < 256; ++i) {
      uint32_t c = i;
      for (int k = 0; k < 8; ++k) c = (c & 1) ? 0xEDB88320u ^ (c >> 1) : c >> 1;
      crcTable[i] = c;
   }
   crcReady = true;
}

static uint32_t crc32of(const std::string &d)
{
   crcInit();
   uint32_t c = 0xFFFFFFFFu;
   for (unsigned char b : d) c = crcTable[(c ^ b) & 0xFF] ^ (c >> 8);
   return c ^ 0xFFFFFFFFu;
}

static void put16(std::string &b, uint16_t v)
{
   b += (char)(v & 0xFF);
   b += (char)((v >> 8) & 0xFF);
}

static void put32(std::string &b, uint32_t v)
{
   b += (char)(v & 0xFF);
   b += (char)((v >> 8) & 0xFF);
   b += (char)((v >> 16) & 0xFF);
   b += (char)((v >> 24) & 0xFF);
}

struct ZipWriter {
   struct Ent { std::string name; uint32_t crc = 0, size = 0, off = 0; };
   std::string buf;
   std::vector<Ent> ents;

   void add(const std::string &name, const std::string &data)
   {
      Ent e;
      e.name = name;
      e.crc = crc32of(data);
      e.size = (uint32_t)data.size();
      e.off = (uint32_t)buf.size();
      put32(buf, 0x04034b50u);
      put16(buf, 20);
      put16(buf, 0);
      put16(buf, 0);                 // stored
      put16(buf, 0);
      put16(buf, 0x21);              // fixed DOS date, deterministic output
      put32(buf, e.crc);
      put32(buf, e.size);
      put32(buf, e.size);
      put16(buf, (uint16_t)name.size());
      put16(buf, 0);
      buf += name;
      buf += data;
      ents.push_back(e);
   }

   bool save(const std::string &path) const
   {
      std::string out = buf;
      const uint32_t cdOff = (uint32_t)out.size();
      for (const auto &e : ents) {
         put32(out, 0x02014b50u);
         put16(out, 20);
         put16(out, 20);
         put16(out, 0);
         put16(out, 0);
         put16(out, 0);
         put16(out, 0x21);
         put32(out, e.crc);
         put32(out, e.size);
         put32(out, e.size);
         put16(out, (uint16_t)e.name.size());
         put16(out, 0);
         put16(out, 0);
         put16(out, 0);
         put16(out, 0);
         put32(out, 0);
         put32(out, e.off);
         out += e.name;
      }
      const uint32_t cdSize = (uint32_t)out.size() - cdOff;
      put32(out, 0x06054b50u);
      put16(out, 0);
      put16(out, 0);
      put16(out, (uint16_t)ents.size());
      put16(out, (uint16_t)ents.size());
      put32(out, cdSize);
      put32(out, cdOff);
      put16(out, 0);

      std::ofstream f(path, std::ios::binary);
      if (!f) return false;
      f.write(out.data(), (std::streamsize)out.size());
      return f.good();
   }
};

// ------------------------------------------------------------------ xlsx
static std::string colName(int c)          // 1 -> A
{
   std::string s;
   while (c > 0) {
      int m = (c - 1) % 26;
      s.insert(s.begin(), (char)('A' + m));
      c = (c - 1) / 26;
   }
   return s;
}

struct SheetCell {
   bool numeric = false;
   double num = 0;
   std::string text;
};

struct SheetRow {
   std::vector<SheetCell> cells;
   bool bold = false;
};

static std::string sheetXml(const std::vector<SheetRow> &rows)
{
   std::string x =
      "<?xml version=\"1.0\" encoding=\"UTF-8\" standalone=\"yes\"?>"
      "<worksheet xmlns=\"http://schemas.openxmlformats.org/spreadsheetml/2006/main\">"
      "<sheetData>";
   for (size_t r = 0; r < rows.size(); ++r) {
      x += "<row r=\"" + std::to_string(r + 1) + "\">";
      for (size_t c = 0; c < rows[r].cells.size(); ++c) {
         const SheetCell &cc = rows[r].cells[c];
         const std::string ref = colName((int)c + 1) + std::to_string(r + 1);
         const std::string style = rows[r].bold ? " s=\"1\"" : "";
         if (cc.numeric) {
            char buf[64];
            std::snprintf(buf, sizeof buf, "%.6g", cc.num);
            x += "<c r=\"" + ref + "\"" + style + "><v>" + buf + "</v></c>";
         } else if (!cc.text.empty()) {
            x += "<c r=\"" + ref + "\"" + style + " t=\"inlineStr\"><is><t xml:space=\"preserve\">" +
                 xmlEsc(cc.text) + "</t></is></c>";
         }
      }
      x += "</row>";
   }
   x += "</sheetData></worksheet>";
   return x;
}

static const char *STYLES_XML =
   "<?xml version=\"1.0\" encoding=\"UTF-8\" standalone=\"yes\"?>"
   "<styleSheet xmlns=\"http://schemas.openxmlformats.org/spreadsheetml/2006/main\">"
   "<fonts count=\"2\"><font><sz val=\"11\"/><name val=\"Calibri\"/></font>"
   "<font><b/><sz val=\"11\"/><name val=\"Calibri\"/></font></fonts>"
   "<fills count=\"2\"><fill><patternFill patternType=\"none\"/></fill>"
   "<fill><patternFill patternType=\"gray125\"/></fill></fills>"
   "<borders count=\"1\"><border/></borders>"
   "<cellStyleXfs count=\"1\"><xf numFmtId=\"0\" fontId=\"0\" fillId=\"0\" borderId=\"0\"/></cellStyleXfs>"
   "<cellXfs count=\"2\"><xf numFmtId=\"0\" fontId=\"0\" fillId=\"0\" borderId=\"0\" xfId=\"0\"/>"
   "<xf numFmtId=\"0\" fontId=\"1\" fillId=\"0\" borderId=\"0\" xfId=\"0\" applyFont=\"1\"/></cellXfs>"
   "</styleSheet>";

static bool writeXlsx(const std::string &path, const std::vector<SheetRow> &stream,
                      const std::vector<SheetRow> &all, const std::vector<SheetRow> &settings)
{
   const std::string ct =
      "<?xml version=\"1.0\" encoding=\"UTF-8\" standalone=\"yes\"?>"
      "<Types xmlns=\"http://schemas.openxmlformats.org/package/2006/content-types\">"
      "<Default Extension=\"rels\" ContentType=\"application/vnd.openxmlformats-package.relationships+xml\"/>"
      "<Default Extension=\"xml\" ContentType=\"application/xml\"/>"
      "<Override PartName=\"/xl/workbook.xml\" ContentType=\"application/vnd.openxmlformats-officedocument.spreadsheetml.sheet.main+xml\"/>"
      "<Override PartName=\"/xl/worksheets/sheet1.xml\" ContentType=\"application/vnd.openxmlformats-officedocument.spreadsheetml.worksheet+xml\"/>"
      "<Override PartName=\"/xl/worksheets/sheet2.xml\" ContentType=\"application/vnd.openxmlformats-officedocument.spreadsheetml.worksheet+xml\"/>"
      "<Override PartName=\"/xl/worksheets/sheet3.xml\" ContentType=\"application/vnd.openxmlformats-officedocument.spreadsheetml.worksheet+xml\"/>"
      "<Override PartName=\"/xl/styles.xml\" ContentType=\"application/vnd.openxmlformats-officedocument.spreadsheetml.styles+xml\"/>"
      "</Types>";

   const std::string rels =
      "<?xml version=\"1.0\" encoding=\"UTF-8\" standalone=\"yes\"?>"
      "<Relationships xmlns=\"http://schemas.openxmlformats.org/package/2006/relationships\">"
      "<Relationship Id=\"rId1\" Type=\"http://schemas.openxmlformats.org/officeDocument/2006/relationships/officeDocument\" Target=\"xl/workbook.xml\"/>"
      "</Relationships>";

   const std::string wb =
      "<?xml version=\"1.0\" encoding=\"UTF-8\" standalone=\"yes\"?>"
      "<workbook xmlns=\"http://schemas.openxmlformats.org/spreadsheetml/2006/main\" "
      "xmlns:r=\"http://schemas.openxmlformats.org/officeDocument/2006/relationships\">"
      "<sheets><sheet name=\"Stream\" sheetId=\"1\" r:id=\"rId1\"/>"
      "<sheet name=\"All quoted\" sheetId=\"2\" r:id=\"rId2\"/>"
      "<sheet name=\"Settings\" sheetId=\"3\" r:id=\"rId3\"/></sheets></workbook>";

   const std::string wbRels =
      "<?xml version=\"1.0\" encoding=\"UTF-8\" standalone=\"yes\"?>"
      "<Relationships xmlns=\"http://schemas.openxmlformats.org/package/2006/relationships\">"
      "<Relationship Id=\"rId1\" Type=\"http://schemas.openxmlformats.org/officeDocument/2006/relationships/worksheet\" Target=\"worksheets/sheet1.xml\"/>"
      "<Relationship Id=\"rId2\" Type=\"http://schemas.openxmlformats.org/officeDocument/2006/relationships/worksheet\" Target=\"worksheets/sheet2.xml\"/>"
      "<Relationship Id=\"rId3\" Type=\"http://schemas.openxmlformats.org/officeDocument/2006/relationships/worksheet\" Target=\"worksheets/sheet3.xml\"/>"
      "<Relationship Id=\"rId4\" Type=\"http://schemas.openxmlformats.org/officeDocument/2006/relationships/styles\" Target=\"styles.xml\"/>"
      "</Relationships>";

   ZipWriter z;
   z.add("[Content_Types].xml", ct);
   z.add("_rels/.rels", rels);
   z.add("xl/workbook.xml", wb);
   z.add("xl/_rels/workbook.xml.rels", wbRels);
   z.add("xl/styles.xml", STYLES_XML);
   z.add("xl/worksheets/sheet1.xml", sheetXml(stream));
   z.add("xl/worksheets/sheet2.xml", sheetXml(all));
   z.add("xl/worksheets/sheet3.xml", sheetXml(settings));
   return z.save(path);
}

// ------------------------------------------------------------------ pdf
static std::string pdfEsc(const std::string &in)
{
   std::string o;
   for (unsigned char c : in) {
      if (c == '(' || c == ')' || c == '\\') { o += '\\'; o += (char)c; }
      else if (c >= 0x20 && c < 0x7f) o += (char)c;
      else if (c >= 0x80) o += '?';
   }
   return o;
}

struct Pdf {
   std::vector<std::string> obj;      // 1-indexed
   int add(const std::string &body) { obj.push_back(body); return (int)obj.size(); }

   bool save(const std::string &path) const
   {
      std::string out = "%PDF-1.4\n%\xe2\xe3\xcf\xd3\n";
      std::vector<long> offs(obj.size() + 1, 0);
      for (size_t i = 0; i < obj.size(); ++i) {
         offs[i + 1] = (long)out.size();
         out += std::to_string(i + 1) + " 0 obj\n" + obj[i] + "\nendobj\n";
      }
      const long xref = (long)out.size();
      out += "xref\n0 " + std::to_string(obj.size() + 1) + "\n";
      out += "0000000000 65535 f \n";
      for (size_t i = 1; i <= obj.size(); ++i) {
         char buf[32];
         std::snprintf(buf, sizeof buf, "%010ld 00000 n \n", offs[i]);
         out += buf;
      }
      out += "trailer\n<< /Size " + std::to_string(obj.size() + 1) + " /Root 1 0 R >>\n";
      out += "startxref\n" + std::to_string(xref) + "\n%%EOF\n";
      std::ofstream f(path, std::ios::binary);
      if (!f) return false;
      f.write(out.data(), (std::streamsize)out.size());
      return f.good();
   }
};


// ------------------------------------------------------------------ report bodies
static SheetCell num(double v) { SheetCell c; c.numeric = true; c.num = v; return c; }
static SheetCell txt(const std::string &t) { SheetCell c; c.text = t; return c; }

static std::vector<SheetRow> streamSheet(const View &v, const std::string &generated)
{
   std::vector<SheetRow> rows;
   SheetRow h;
   h.bold = true;
   for (const char *c : {"Symbol", "Name", "Last", "Chg %", "Chg $", "Volume", "Market cap",
                         "Day low", "Day high", "52w low", "52w high", "Off 52w high %",
                         "Sector", "Quote age (s)", "Pinned"})
      h.cells.push_back(txt(c));
   rows.push_back(h);

   for (const auto &sym : v.batch) {
      auto it = v.rows.find(sym);
      if (it == v.rows.end()) continue;
      const Row &r = it->second;
      bool pinned = false;
      for (const auto &p : v.pins) if (p == sym) { pinned = true; break; }
      SheetRow row;
      row.cells = { txt(r.sym), txt(r.name), num(r.price), num(r.chgPct), num(r.chg), num(r.vol),
                    num(r.mcap), num(r.dayLo), num(r.dayHi), num(r.lo52), num(r.hi52),
                    num(r.hi52 > 0 ? (r.price / r.hi52 - 1.0) * 100.0 : 0.0),
                    txt(r.sector), num((double)(nowSec() - r.seen)), txt(pinned ? "yes" : "") };
      rows.push_back(row);
   }
   (void)generated;
   return rows;
}

static std::vector<SheetRow> allQuotedSheet(const View &v)
{
   std::vector<SheetRow> rows;
   SheetRow h;
   h.bold = true;
   for (const char *c : {"Symbol", "Name", "Last", "Chg %", "Volume", "Market cap", "Sector", "Quote age (s)"})
      h.cells.push_back(txt(c));
   rows.push_back(h);
   std::vector<std::string> syms;
   for (const auto &kv : v.rows) if (kv.second.live) syms.push_back(kv.first);
   std::sort(syms.begin(), syms.end(), [&v](const std::string &a, const std::string &b) {
      return v.rows.at(a).chgPct > v.rows.at(b).chgPct;
   });
   for (const auto &sym : syms) {
      const Row &r = v.rows.at(sym);
      SheetRow row;
      row.cells = { txt(r.sym), txt(r.name), num(r.price), num(r.chgPct), num(r.vol), num(r.mcap),
                    txt(r.sector), num((double)(nowSec() - r.seen)) };
      rows.push_back(row);
   }
   return rows;
}

static std::vector<SheetRow> settingsSheet(const View &v, const std::string &generated)
{
   std::vector<SheetRow> rows;
   auto line = [&rows](const std::string &k, const std::string &val, bool numeric = false, double n = 0) {
      SheetRow r;
      r.cells.push_back(txt(k));
      r.cells.push_back(numeric ? num(n) : txt(val));
      rows.push_back(r);
   };
   SheetRow h;
   h.bold = true;
   h.cells = { txt("Setting"), txt("Value") };
   rows.push_back(h);
   line("Generated", generated);
   line("Universe size", "", true, (double)v.universe.size());
   line("Batch index", "", true, (double)v.batchIndex);
   line("Batch count", "", true, (double)v.batchCount);
   line("Symbols in this report", "", true, (double)v.batch.size());
   line("Max price", "", true, v.maxPrice);
   line("Min volume", "", true, v.minVol);
   line("Refresh interval (s)", "", true, (double)v.interval);
   line("Paused", v.paused ? "yes" : "no");
   line("Status", v.status);
   line("Last error", v.error.empty() ? "none" : v.error);
   line("Pinned", [&] {
      std::string j;
      for (size_t i = 0; i < v.pins.size(); ++i) { if (i) j += ", "; j += v.pins[i]; }
      return j.empty() ? std::string("none") : j;
   }());
   line("", "");
   line("Universe source", "api.nasdaq.com/api/screener/stocks (download=true)");
   line("Quote source", "Yahoo Finance v7/finance/quote, one request per 15 symbols, crumb-authenticated");
   line("Note", "Quotes are Yahoo's and can be delayed; the age column is seconds since the quote arrived.");
   line("Note", "Not investment advice.");
   return rows;
}

static bool writePdfReport(const std::string &path, const View &v, const std::string &generated)
{
   const double PW = 842, PH = 595;          // A4 landscape in points
   const double xcol[9] = { 30, 92, 250, 320, 385, 470, 545, 640, 745 };
   const double M = 28;

   std::vector<std::string> pages;
   std::string ops;
   int pageNo = 1;

   auto header = [&]() {
      ops += "BT /F2 17 Tf " + std::to_string((int)M) + " 552 Td (CHEAPSCAN STREAM) Tj ET\n";
      char sub[256];
      std::snprintf(sub, sizeof sub, "under $%.2f  -  %zu symbols in this report  -  universe %zu  -  %s",
                    v.maxPrice, v.batch.size(), v.universe.size(), generated.c_str());
      ops += "BT /F1 9 Tf " + std::to_string((int)M) + " 536 Td (" + pdfEsc(sub) + ") Tj ET\n";
      ops += "0.78 0.76 0.70 RG 0.8 w " + std::to_string((int)M) + " 528 m " +
             std::to_string((int)(PW - M)) + " 528 l S\n";
      const char *heads[9] = {"SYMBOL", "NAME", "LAST", "CHG %", "VOLUME", "MKT CAP", "52W RANGE", "SECTOR", "AGE"};
      for (int i = 0; i < 9; ++i)
         ops += "BT /F2 8 Tf " + std::to_string((int)xcol[i]) + " 514 Td (" + pdfEsc(heads[i]) + ") Tj ET\n";
      ops += "0.86 0.84 0.79 RG 0.6 w " + std::to_string((int)M) + " 508 m " +
             std::to_string((int)(PW - M)) + " 508 l S\n";
      int up = 0, down = 0;
      double sum = 0;
      for (const auto &sym : v.batch) {
         auto it = v.rows.find(sym);
         if (it == v.rows.end() || !it->second.live) continue;
         if (it->second.chgPct > 0) ++up;
         else if (it->second.chgPct < 0) ++down;
         sum += it->second.chgPct;
      }
      const int n = up + down;
      char line[200];
      std::snprintf(line, sizeof line, "%d up  -  %d down  -  average move %+.2f%%  -  interval %ds",
                    up, down, n ? sum / n : 0.0, v.interval);
      ops += "BT /F1 8.5 Tf " + std::to_string((int)M) + " 494 Td (" + pdfEsc(line) + ") Tj ET\n";
   };
   auto footer = [&]() {
      ops += "BT /F1 7.5 Tf " + std::to_string((int)M) + " 20 Td (Source: Nasdaq screener for the universe, "
             "Yahoo Finance for quotes. Quotes can be delayed - age is seconds since arrival.) Tj ET\n";
      ops += "BT /F1 7.5 Tf " + std::to_string((int)(PW - M - 60)) + " 20 Td (page " +
             std::to_string(pageNo) + ") Tj ET\n";
   };

   header();
   double y = 476;
   for (const auto &sym : v.batch) {
      auto it = v.rows.find(sym);
      if (it == v.rows.end()) continue;
      const Row &r = it->second;
      if (y < 40) {
         footer();
         pages.push_back(ops);
         ops.clear();
         ++pageNo;
         header();
         y = 476;
      }
      char b0[64], b1[64], b2[64], b3[64], b4[64], b5[64], b6[64], b7[64];
      std::snprintf(b0, sizeof b0, "%s", r.sym.c_str());
      std::string nm = r.name.length() > 30 ? r.name.substr(0, 29) + "." : r.name;
      std::snprintf(b1, sizeof b1, "%s", nm.c_str());
      std::snprintf(b2, sizeof b2, "%.2f", r.price);
      std::snprintf(b3, sizeof b3, "%+.2f%%", r.chgPct);
      std::snprintf(b4, sizeof b4, "%s", fmt_money(r.vol).c_str());
      std::snprintf(b5, sizeof b5, "%s", r.mcap > 0 ? fmt_money(r.mcap).c_str() : "-");
      std::snprintf(b6, sizeof b6, "%.2f-%.2f", r.lo52, r.hi52);
      std::string sec = r.sector.length() > 18 ? r.sector.substr(0, 17) + "." : r.sector;
      std::snprintf(b7, sizeof b7, "%s", sec.c_str());
      char age[32];
      std::snprintf(age, sizeof age, "%llds", r.seen > 0 ? (long long)(nowSec() - r.seen) : 0LL);

      const char *vals[9] = { b0, b1, b2, b3, b4, b5, b6, b7, age };
      for (int i = 0; i < 9; ++i)
         ops += "BT /F1 8.5 Tf " + std::to_string((int)xcol[i]) + " " + std::to_string((int)y) +
                " Td (" + pdfEsc(vals[i]) + ") Tj ET\n";

      if (r.chgPct > 0.0001) ops += "0.09 0.45 0.20 rg ";
      else if (r.chgPct < -0.0001) ops += "0.70 0.20 0.12 rg ";
      else ops += "0.25 0.25 0.25 rg ";
      ops += "BT /F1 8.5 Tf " + std::to_string((int)xcol[2]) + " " + std::to_string((int)y) +
             " Td (" + pdfEsc(b2) + ") Tj ET\n";
      ops += "BT /F1 8.5 Tf " + std::to_string((int)xcol[3]) + " " + std::to_string((int)y) +
             " Td (" + pdfEsc(b3) + ") Tj ET\n";
      ops += "0 0 0 rg\n";
      y -= 14.5;
   }
   footer();
   pages.push_back(ops);

   // Object numbering is fixed up front: 1 catalog, 2 pages, 3-4 fonts, then one content
   // stream and one page object per page. Building it in this order avoids renumbering
   // references afterwards, which is where handwritten PDFs usually go wrong.
   Pdf pdf;
   pdf.obj.resize(4);
   pdf.obj[2] = "<< /Type /Font /Subtype /Type1 /BaseFont /Helvetica /Encoding /WinAnsiEncoding >>";
   pdf.obj[3] = "<< /Type /Font /Subtype /Type1 /BaseFont /Helvetica-Bold /Encoding /WinAnsiEncoding >>";

   std::vector<int> contentNo, pageIds;
   for (const auto &content : pages) {
      contentNo.push_back((int)pdf.obj.size() + 1);
      pdf.obj.push_back("<< /Length " + std::to_string(content.size()) + " >>\nstream\n" + content + "endstream");
   }
   for (size_t i = 0; i < contentNo.size(); ++i) {
      pageIds.push_back((int)pdf.obj.size() + 1);
      pdf.obj.push_back("<< /Type /Page /Parent 2 0 R /MediaBox [0 0 " + std::to_string((int)PW) + " " +
                        std::to_string((int)PH) + "] /Resources << /Font << /F1 3 0 R /F2 4 0 R >> >> "
                        "/Contents " + std::to_string(contentNo[i]) + " 0 R >>");
   }
   std::string kids;
   for (size_t i = 0; i < pageIds.size(); ++i) {
      if (i) kids += " ";
      kids += std::to_string(pageIds[i]) + " 0 R";
   }
   pdf.obj[0] = "<< /Type /Catalog /Pages 2 0 R >>";
   pdf.obj[1] = "<< /Type /Pages /Kids [" + kids + "] /Count " + std::to_string(pageIds.size()) + " >>";
   return pdf.save(path);
}

// ============================================================================
//  theme plumbing  -  CopperSpice paints chrome from QPalette, so every sheet
//  needs its .pal sidecar or the window keeps the previous colours.
// ============================================================================

static QString themeDir()
{
   const std::string appDir = QCoreApplication::applicationDirPath().toStdString();
   const std::vector<std::string> cands = { appDir + "/themes", appDir + "/../themes",
                                            "F:/cheapscan/gui/themes" };
   for (const auto &d : cands) if (QDir(qs(d)).exists()) return qs(d);
   return qs(appDir + "/themes");
}

static void applyThemeTo(QWidget *w, const QString &path)
{
   QFile f(path);
   if (!f.open(QIODevice::ReadOnly)) return;
   const QByteArray raw = f.readAll();
   f.close();
   w->setStyleSheet(QString::fromUtf8(raw.constData(), (int)raw.size()));

   const QString palPath = path.left(path.size() - 4) + ".pal";
   QFile pf(palPath);
   if (!pf.open(QIODevice::ReadOnly)) return;
   const QByteArray praw = pf.readAll();
   pf.close();

   std::map<std::string, std::string> col;
   std::string line;
   const std::string text(praw.constData(), (size_t)praw.size());
   for (size_t i = 0; i <= text.size(); ++i) {
      const char c = (i < text.size()) ? text[i] : '\n';
      if (c != '\n' && c != '\r') { line += c; continue; }
      const size_t eq = line.find('=');
      if (eq != std::string::npos) {
         std::string k = line.substr(0, eq), v = line.substr(eq + 1);
         if (!k.empty() && !v.empty()) col[k] = v;
      }
      line.clear();
   }
   auto pick = [&col](const char *k, const char *d) {
      auto it = col.find(k);
      return (it == col.end()) ? std::string(d) : it->second;
   };

   QPalette p = qApp->palette();
   p.setColor(QPalette::Window, QColor(qs(pick("bg", "#11151c"))));
   p.setColor(QPalette::WindowText, QColor(qs(pick("text", "#e6edf3"))));
   p.setColor(QPalette::Base, QColor(qs(pick("surface", "#0d1117"))));
   p.setColor(QPalette::AlternateBase, QColor(qs(pick("bg_alt", "#171d26"))));
   p.setColor(QPalette::Text, QColor(qs(pick("text", "#e6edf3"))));
   p.setColor(QPalette::Button, QColor(qs(pick("bg_alt", "#171d26"))));
   p.setColor(QPalette::ButtonText, QColor(qs(pick("text", "#e6edf3"))));
   p.setColor(QPalette::Highlight, QColor(qs(pick("selection", "#1e3a5f"))));
   p.setColor(QPalette::HighlightedText, QColor(qs(pick("selection_text", "#eaf2ff"))));
   p.setColor(QPalette::Mid, QColor(qs(pick("border", "#232c38"))));
   p.setColor(QPalette::Dark, QColor(qs(pick("border", "#232c38"))));
   p.setColor(QPalette::Shadow, QColor(qs(pick("border", "#232c38"))));
   p.setColor(QPalette::Disabled, QPalette::WindowText, QColor(qs(pick("text_dim", "#8b98a5"))));
   qApp->setPalette(p);

   for (QWidget *x : qApp->allWidgets()) {
      x->setPalette(p);
      if (x->style() != nullptr) { x->style()->unpolish(x); x->style()->polish(x); }
      x->update();
   }
}

// ============================================================================
//  window
// ============================================================================

enum Col { cStar = 0, cSym, cName, cLast, cPct, cChg, cVol, cCap, cDay, c52, cOffHi, cSector, cAge, cCount };

class StreamWindow : public QMainWindow {
 public:
   StreamWindow(double maxP, double minVol, int interval, const QString &theme)
   {
      setWindowTitle(qs("CheapScan Stream  -  CopperSpice 2.1"));
      const QRect avail = QApplication::desktop()->availableGeometry();
      const int w = qMin(1400, int(avail.width() * 0.96));
      const int h = qMin(900, int(avail.height() * 0.94));
      setMinimumSize(900, 520);
      resize(w, h);
      move(avail.x() + (avail.width() - w) / 2, avail.y() + (avail.height() - h) / 2);

      m_maxP = maxP;
      m_minVol = minVol;
      m_interval = interval;

      buildUi();
      populateThemes();
      if (!theme.isEmpty()) {
         const int i = m_theme->findText(theme);
         if (i >= 0) m_theme->setCurrentIndex(i);
      }
      m_eng.setFilters(m_maxP, m_minVol, m_interval);
      m_eng.start();

      m_timer = new QTimer(this);
      m_timer->setInterval(300);
      QObject::connect(m_timer, &QTimer::timeout, this, [this]() { this->refresh(); });
      m_timer->start();
   }

   ~StreamWindow() override { m_eng.stop(); }

   void pinSymbol(const std::string &sym) { m_eng.pin(sym); }

   // Writes whatever the table is showing right now. Both formats are built in-process;
   // no library, no external writer, no temp files.
   std::string exportNow(const std::string &kind)
   {
      const View v = m_eng.view();
      const std::string gen = isoNow();
      std::string dir = QCoreApplication::applicationDirPath().toStdString() + "/exports";
      QDir().mkpath(qs(dir));
      const std::string path = dir + "/cheapscan_" + stampForFile() + "." + kind;
      bool ok = false;
      if (kind == "xlsx") ok = writeXlsx(path, streamSheet(v, gen), allQuotedSheet(v), settingsSheet(v, gen));
      else ok = writePdfReport(path, v, gen);
      statusBar()->showMessage(ok ? qs("saved " + path)
                                  : qs("export failed: " + path), ok ? 8000 : 15000);
      return ok ? path : std::string();
   }

   void shot(const QString &path)
   {
      show();
      // the sheet applied in the constructor is ignored until the window is mapped
      for (int i = 0; i < 60; ++i) { QApplication::processEvents(); sleepMs(100); }
      if (!m_themePaths.empty()) applyThemeTo(this, m_themePaths[(size_t)qMax(0, m_theme->currentIndex())]);
      for (int i = 0; i < 12; ++i) { QApplication::processEvents(); sleepMs(80); }
      grab().save(path);
   }

 private:
   void buildUi()
   {
      auto *central = new QWidget(this);
      auto *root = new QVBoxLayout(central);
      root->setContentsMargins(12, 10, 12, 8);
      root->setSpacing(8);

      // ---------------- header
      auto *head = new QFrame(central);
      auto *hl = new QHBoxLayout(head);
      hl->setContentsMargins(0, 0, 0, 4);
      auto *title = new QLabel(qs("CHEAPSCAN  STREAM"), head);
      QFont tf = title->font();
      tf.setPointSize(tf.pointSize() + 6);
      tf.setBold(true);
      title->setFont(tf);
      hl->addWidget(title);

      auto *sub = new QLabel(qs("under $15   ·   15 at a time   ·   rotating stream"), head);
      QFont sf = sub->font();
      sf.setPointSize(sf.pointSize() - 1);
      sub->setFont(sf);
      sub->setStyleSheet(qs("color:#8b98a5; padding-top:6px;"));
      hl->addWidget(sub);
      hl->addStretch(1);

      m_pill = new QLabel(qs("starting"), head);
      m_pill->setStyleSheet(qs("background:#16351f; color:#7ee2a8; border-radius:11px; padding:5px 12px;"));
      hl->addWidget(m_pill);
      root->addWidget(head);

      // ---------------- search row
      auto *srow = new QHBoxLayout();
      srow->setSpacing(6);
      m_search = new QLineEdit(central);
      m_search->setPlaceholderText(qs("Search any ticker or company  (press Enter)"));
      m_search->setMinimumHeight(30);
      srow->addWidget(m_search, 3);

      m_results = new QComboBox(central);
      m_results->setMinimumHeight(30);
      m_results->setMinimumWidth(240);
      m_results->addItem(qs("-- search to add a ticker --"));
      m_results->setEnabled(false);
      srow->addWidget(m_results, 2);

      m_pinBtn = new QPushButton(qs("Pin"), central);
      m_pinBtn->setMinimumHeight(30);
      srow->addWidget(m_pinBtn);

      m_pauseBtn = new QPushButton(qs("Pause"), central);
      m_pauseBtn->setMinimumHeight(30);
      srow->addWidget(m_pauseBtn);

      m_refBtn = new QPushButton(qs("Reload universe"), central);
      m_refBtn->setMinimumHeight(30);
      srow->addWidget(m_refBtn);

      m_xBtn = new QPushButton(qs("Export XLSX"), central);
      m_xBtn->setMinimumHeight(30);
      srow->addWidget(m_xBtn);

      m_pBtn = new QPushButton(qs("Export PDF"), central);
      m_pBtn->setMinimumHeight(30);
      srow->addWidget(m_pBtn);
      root->addLayout(srow);

      // ---------------- body
      auto *split = new QSplitter(Qt::Horizontal, central);
      auto *left = new QWidget(split);
      auto *lv = new QVBoxLayout(left);
      lv->setContentsMargins(0, 0, 8, 0);
      lv->setSpacing(8);

      auto *gf = new QGroupBox(qs("Filters"), left);
      auto *gfl = new QGridLayout(gf);
      gfl->addWidget(new QLabel(qs("Max price"), gf), 0, 0);
      m_maxSpin = new QDoubleSpinBox(gf);
      m_maxSpin->setRange(0.5, 500.0);
      m_maxSpin->setDecimals(2);
      m_maxSpin->setPrefix(qs("$"));
      m_maxSpin->setValue(m_maxP);
      gfl->addWidget(m_maxSpin, 0, 1);

      gfl->addWidget(new QLabel(qs("Min volume (k)"), gf), 1, 0);
      m_volSpin = new QSpinBox(gf);
      m_volSpin->setRange(10, 20000);
      m_volSpin->setSingleStep(50);
      m_volSpin->setValue((int)(m_minVol / 1000));
      gfl->addWidget(m_volSpin, 1, 1);

      gfl->addWidget(new QLabel(qs("Refresh every"), gf), 2, 0);
      m_intSpin = new QSpinBox(gf);
      m_intSpin->setRange(3, 120);
      m_intSpin->setSuffix(qs(" s"));
      m_intSpin->setValue(m_interval);
      gfl->addWidget(m_intSpin, 2, 1);
      lv->addWidget(gf);

      auto *gp = new QGroupBox(qs("Pinned"), left);
      auto *gpl = new QVBoxLayout(gp);
      m_pins = new QListWidget(gp);
      gpl->addWidget(m_pins);
      m_unpinBtn = new QPushButton(qs("Unpin selected"), gp);
      gpl->addWidget(m_unpinBtn);
      lv->addWidget(gp, 1);

      auto *gt = new QGroupBox(qs("Theme"), left);
      auto *gtl = new QVBoxLayout(gt);
      m_theme = new QComboBox(gt);
      gtl->addWidget(m_theme);
      lv->addWidget(gt);

      m_stats = new QLabel(qs(""), left);
      m_stats->setWordWrap(true);
      m_stats->setStyleSheet(qs("color:#8b98a5; font-size:11px;"));
      lv->addWidget(m_stats);

      split->addWidget(left);

      auto *right = new QWidget(split);
      auto *rv = new QVBoxLayout(right);
      rv->setContentsMargins(0, 0, 0, 0);
      rv->setSpacing(6);

      m_table = new QTableWidget(right);
      m_table->setColumnCount(cCount);
      QStringList heads;
      heads << "PIN" << "SYMBOL" << "NAME" << "LAST" << "CHG %" << "CHG $"
            << "VOLUME" << "MKT CAP" << "DAY RANGE" << "52W RANGE" << "OFF HIGH" << "SECTOR" << "AGE";
      m_table->setHorizontalHeaderLabels(heads);
      m_table->verticalHeader()->setVisible(false);
      m_table->setAlternatingRowColors(true);
      m_table->setSortingEnabled(false);
      m_table->setSelectionBehavior(QAbstractItemView::SelectRows);
      m_table->setSelectionMode(QAbstractItemView::SingleSelection);
      m_table->setEditTriggers(QAbstractItemView::NoEditTriggers);
      m_table->horizontalHeader()->setSectionResizeMode(cName, QHeaderView::Stretch);
      m_table->horizontalHeader()->setSectionResizeMode(cSector, QHeaderView::Stretch);
      m_table->setColumnWidth(cStar, 38);
      m_table->setColumnWidth(cSym, 78);
      m_table->setColumnWidth(cLast, 78);
      m_table->setColumnWidth(cPct, 74);
      m_table->setColumnWidth(cChg, 66);
      m_table->setColumnWidth(cVol, 86);
      m_table->setColumnWidth(cCap, 78);
      m_table->setColumnWidth(cDay, 116);
      m_table->setColumnWidth(c52, 116);
      m_table->setColumnWidth(cOffHi, 74);
      m_table->setColumnWidth(cAge, 52);
      m_table->setShowGrid(false);
      rv->addWidget(m_table, 1);

      auto *detail = new QFrame(right);
      detail->setFrameShape(QFrame::StyledPanel);
      auto *dl = new QHBoxLayout(detail);
      dl->setContentsMargins(10, 6, 10, 6);
      dl->setSpacing(16);
      m_dSym = new QLabel(qs("--"), detail);
      QFont df = m_dSym->font();
      df.setPointSize(df.pointSize() + 4);
      df.setBold(true);
      m_dSym->setFont(df);
      dl->addWidget(m_dSym);
      m_dName = new QLabel(qs("select a row"), detail);
      m_dName->setStyleSheet(qs("color:#8b98a5;"));
      dl->addWidget(m_dName, 1);
      m_dPrice = new QLabel(qs("--"), detail);
      m_dPrice->setFont(df);
      dl->addWidget(m_dPrice);
      m_dStats = new QLabel(qs(""), detail);
      m_dStats->setStyleSheet(qs("color:#8b98a5;"));
      dl->addWidget(m_dStats, 2);
      rv->addWidget(detail);

      split->addWidget(right);
      split->setSizes(QList<int>() << 290 << 1080);
      root->addWidget(split, 1);

      setCentralWidget(central);
      statusBar()->showMessage(qs("loading universe three hundred, then rotating 15 at a time"));

      // ---------------- wiring
      QObject::connect(m_search, &QLineEdit::returnPressed, this, [this]() {
         const std::string q = m_search->text().toStdString();
         if (q.size() >= 1) { m_results->clear(); m_results->addItem(qs("searching...")); m_eng.requestSearch(q); }
      });
      QObject::connect(m_pinBtn, &QPushButton::clicked, this, [this]() {
         if (m_results->count() == 0) return;
         const std::string t = m_results->currentText().toStdString();
         const size_t sp = t.find(' ');
         const std::string sym = sp == std::string::npos ? t : t.substr(0, sp);
         if (!sym.empty()) { m_eng.pin(sym); m_eng.refreshUniverse(); }
      });
      QObject::connect(m_pauseBtn, &QPushButton::clicked, this, [this]() {
         m_paused = !m_paused;
         m_eng.setPaused(m_paused);
         m_pauseBtn->setText(qs(m_paused ? "Resume" : "Pause"));
      });
      QObject::connect(m_refBtn, &QPushButton::clicked, this, [this]() { m_eng.refreshUniverse(); });
      QObject::connect(m_xBtn, &QPushButton::clicked, this, [this]() { exportNow("xlsx"); });
      QObject::connect(m_pBtn, &QPushButton::clicked, this, [this]() { exportNow("pdf"); });
      QObject::connect(m_unpinBtn, &QPushButton::clicked, this, [this]() {
         auto *it = m_pins->currentItem();
         if (!it) return;
         m_eng.unpin(it->text().toStdString());
      });
      typedef void (QDoubleSpinBox::*DblSig)(double);
      QObject::connect(m_maxSpin, static_cast<DblSig>(&QDoubleSpinBox::valueChanged), this, [this](double v) {
         m_maxP = v; m_eng.setFilters(m_maxP, m_minVol, m_interval);
      });
      typedef void (QSpinBox::*IntSig)(int);
      QObject::connect(m_volSpin, static_cast<IntSig>(&QSpinBox::valueChanged), this, [this](int v) {
         m_minVol = v * 1000.0; m_eng.setFilters(m_maxP, m_minVol, m_interval);
      });
      QObject::connect(m_intSpin, static_cast<IntSig>(&QSpinBox::valueChanged), this, [this](int v) {
         m_interval = v; m_eng.setFilters(m_maxP, m_minVol, m_interval);
      });
      typedef void (QComboBox::*CmbSig)(int);
      QObject::connect(m_theme, static_cast<CmbSig>(&QComboBox::currentIndexChanged), this, [this](int i) {
         if (i >= 0 && (size_t)i < m_themePaths.size()) applyThemeTo(this, m_themePaths[(size_t)i]);
      });
      QObject::connect(m_table, &QTableWidget::cellClicked, this, [this](int r, int) { showDetail(r); });
      typedef void (QTableWidget::*CellSig)(int, int, int, int);
      QObject::connect(m_table, static_cast<CellSig>(&QTableWidget::currentCellChanged), this,
                       [this](int r, int, int, int) { if (r >= 0) showDetail(r); });
      typedef void (QHeaderView::*HdrSig)(int);
      QObject::connect(m_table->horizontalHeader(), static_cast<HdrSig>(&QHeaderView::sectionClicked), this, [this](int c) {
         if (m_sortCol == c) m_sortDesc = !m_sortDesc; else { m_sortCol = c; m_sortDesc = true; }
         if (c == cName || c == cSector || c == cSym) m_sortDesc = false;
         m_shown.clear();      // force a rebuild in the new order
      });
   }

   void populateThemes()
   {
      m_themePaths.clear();
      m_theme->clear();
      const QDir d(themeDir());
      QStringList files = d.entryList(QStringList() << "*.qss", QDir::Files, QDir::Name);
      std::vector<std::string> seen;
      for (int i = 0; i < files.size(); ++i) {
         const QString label = QFileInfo(files.at(i)).completeBaseName();
         std::string key = label.toStdString();
         for (auto &c : key) { if (c == ' ' || c == '-' || c == '_') c = 0; }
         bool dup = false;
         for (const auto &k : seen) if (k == key) { dup = true; break; }
         if (dup) continue;
         seen.push_back(key);
         m_themePaths.push_back(d.absoluteFilePath(files.at(i)));
         m_theme->addItem(label);
      }
      if (m_theme->count() == 0) { m_theme->addItem(qs("(no themes found)")); return; }
      // default to a dark theme by name when present
      for (int i = 0; i < m_theme->count(); ++i) {
         const QString t = m_theme->itemText(i).toLower();
         if (t.contains("midnight") || t.contains("graphite") || t.contains("dracula")) {
            m_theme->setCurrentIndex(i);
            break;
         }
      }
   }

   // ---------------------------------------------------------------- refresh
   static bool contains(const std::vector<std::string> &v, const std::string &s)
   {
      for (const auto &x : v) if (x == s) return true;
      return false;
   }

   double sortValue(const Row &r, int col) const
   {
      switch (col) {
         case cPct: return r.chgPct;
         case cChg: return r.chg;
         case cLast: return r.price;
         case cVol: return r.vol;
         case cCap: return r.mcap;
         case cOffHi: return r.hi52 > 0 ? (r.price / r.hi52 - 1.0) : -9;
         case cAge: return (double)(nowSec() - r.seen);
         default: return 0;
      }
   }

   void refresh()
   {
      const View v = m_eng.view();

      std::vector<std::string> disp = v.pins;
      for (const auto &s : v.batch) if (!contains(disp, s)) disp.push_back(s);

      if (m_sortCol >= 0) {
         std::stable_sort(disp.begin(), disp.end(), [&](const std::string &a, const std::string &b) {
            auto ia = v.rows.find(a);
            auto ib = v.rows.find(b);
            if (ia == v.rows.end() || ib == v.rows.end()) return a < b;
            const Row &ra = ia->second, &rb = ib->second;
            if (m_sortCol == cName || m_sortCol == cSector || m_sortCol == cSym) {
               const std::string &sa = m_sortCol == cName ? ra.name : (m_sortCol == cSector ? ra.sector : ra.sym);
               const std::string &sb = m_sortCol == cName ? rb.name : (m_sortCol == cSector ? rb.sector : rb.sym);
               return m_sortDesc ? sa > sb : sa < sb;
            }
            const double va = sortValue(ra, m_sortCol), vb = sortValue(rb, m_sortCol);
            return m_sortDesc ? va > vb : va < vb;
         });
      }

      if (disp != m_shown) {
         m_table->setRowCount((int)disp.size());
         m_shown = disp;
      }
      if (!m_autoSelected) {
         for (int i = 0; i < (int)m_shown.size(); ++i) {
            auto it = v.rows.find(m_shown[(size_t)i]);
            if (it == v.rows.end() || !it->second.live) continue;
            m_autoSelected = true;
            m_table->selectRow(i);
            showDetail(i);
            break;
         }
      }

      for (int i = 0; i < (int)m_shown.size(); ++i) {
         auto it = v.rows.find(m_shown[(size_t)i]);
         if (it == v.rows.end()) continue;
         setRow(i, it->second, contains(v.pins, m_shown[(size_t)i]), v.interval);
      }

      // pinned list
      if (m_pins->count() != (int)v.pins.size()) {
         m_pins->clear();
         for (const auto &p : v.pins) m_pins->addItem(qs(p));
      }

      // search results
      if (v.searchDone && m_searchPending != v.query) {
         m_searchPending = v.query;
         m_results->clear();
         for (const auto &sr : v.search) m_results->addItem(qs(sr.first + "   " + sr.second));
         if (v.search.empty()) m_results->addItem(qs("no match"));
         m_results->setEnabled(!v.search.empty());
      }

      m_pill->setText(qs(v.paused ? "paused" : "live"));
      m_pill->setStyleSheet(v.paused
         ? qs("background:#3a2a12; color:#f0b429; border-radius:11px; padding:5px 12px;")
         : qs("background:#16351f; color:#7ee2a8; border-radius:11px; padding:5px 12px;"));

      std::string stats = v.status;
      if (!v.error.empty()) stats += "   ·   " + v.error;
      stats += "\nuniverse " + std::to_string(v.universe.size()) + " symbols   ·   max $" +
               std::to_string((int)v.maxPrice) + "   ·   every " + std::to_string(v.interval) + "s";
      m_stats->setText(qs(stats));
      statusBar()->showMessage(qs("universe " + std::to_string(v.universe.size()) + "  ·  " +
                                  v.status + (v.error.empty() ? "" : "  ·  " + v.error)));
   }

   void setRow(int row, const Row &r, bool pinned, int interval)
   {
      auto cell = [&](int c, const std::string &txt) {
         QTableWidgetItem *it = m_table->item(row, c);
         if (!it) { it = new QTableWidgetItem(); m_table->setItem(row, c, it); }
         if (it->text().toStdString() != txt) it->setText(qs(txt));
         return it;
      };

      cell(cStar, pinned ? "*" : "");
      cell(cSym, r.sym);

      char buf[160];
      std::snprintf(buf, sizeof buf, "%.2f", r.price);
      QTableWidgetItem *last = cell(cLast, buf);
      std::snprintf(buf, sizeof buf, "%+.2f%%", r.chgPct);
      QTableWidgetItem *pcti = cell(cPct, buf);
      std::snprintf(buf, sizeof buf, "%+.2f", r.chg);
      QTableWidgetItem *chgi = cell(cChg, buf);

      const bool up = r.chgPct > 0.0001, down = r.chgPct < -0.0001;
      const QColor good(qs("#3fb950")), bad(qs("#f85149"));
      const bool stale = r.seen > 0 && (nowSec() - r.seen) > (long long)(interval * 3 + 15);
      QColor col = up ? good : (down ? bad : QColor(qs("#8b98a5")));
      if (stale) col = QColor(qs("#5a6470"));
      last->setForeground(QBrush(col));
      pcti->setForeground(QBrush(col));
      chgi->setForeground(QBrush(col));

      cell(cName, r.name.length() > 34 ? r.name.substr(0, 33) + "." : r.name);
      cell(cVol, fmt_money(r.vol));
      cell(cCap, r.mcap > 0 ? fmt_money(r.mcap) : "-");
      std::snprintf(buf, sizeof buf, "%.2f - %.2f", r.dayLo, r.dayHi);
      cell(cDay, r.dayHi > 0 ? buf : "-");
      std::snprintf(buf, sizeof buf, "%.2f - %.2f", r.lo52, r.hi52);
      cell(c52, r.hi52 > 0 ? buf : "-");
      std::snprintf(buf, sizeof buf, "%.1f%%", r.hi52 > 0 ? (r.price / r.hi52 - 1.0) * 100.0 : 0.0);
      cell(cOffHi, r.hi52 > 0 ? buf : "-");
      cell(cSector, r.sector.length() > 18 ? r.sector.substr(0, 17) + "." : r.sector);
      std::snprintf(buf, sizeof buf, "%llds", r.seen > 0 ? (long long)(nowSec() - r.seen) : 0LL);
      cell(cAge, r.seen > 0 ? buf : "-");

      QTableWidgetItem *nameIt = m_table->item(row, cName);
      if (nameIt) nameIt->setToolTip(qs(r.name + "  ·  " + r.sector));
   }

   void showDetail(int row)
   {
      if (row < 0 || row >= (int)m_shown.size()) return;
      const View v = m_eng.view();
      auto it = v.rows.find(m_shown[(size_t)row]);
      if (it == v.rows.end()) return;
      const Row &r = it->second;
      m_dSym->setText(qs(r.sym));
      m_dName->setText(qs(r.name));
      char buf[96];
      std::snprintf(buf, sizeof buf, "%.2f  (%+.2f%%)", r.price, r.chgPct);
      m_dPrice->setText(qs(buf));
      m_dPrice->setStyleSheet(r.chgPct >= 0 ? qs("color:#3fb950;") : qs("color:#f85149;"));
      std::snprintf(buf, sizeof buf, "day %.2f-%.2f   ·   52w %.2f-%.2f   ·   vol %s   ·   cap %s   ·   %s",
                    r.dayLo, r.dayHi, r.lo52, r.hi52, fmt_money(r.vol).c_str(),
                    r.mcap > 0 ? fmt_money(r.mcap).c_str() : "-", r.sector.c_str());
      m_dStats->setText(qs(buf));
   }

 public:
   std::vector<QString> m_themePaths;

 private:
   Engine m_eng;
   QTimer *m_timer = nullptr;
   QTableWidget *m_table = nullptr;
   QLineEdit *m_search = nullptr;
   QComboBox *m_results = nullptr;
   QComboBox *m_theme = nullptr;
   QPushButton *m_pinBtn = nullptr, *m_pauseBtn = nullptr, *m_refBtn = nullptr, *m_unpinBtn = nullptr;
   QPushButton *m_xBtn = nullptr, *m_pBtn = nullptr;
   QDoubleSpinBox *m_maxSpin = nullptr;
   QSpinBox *m_volSpin = nullptr, *m_intSpin = nullptr;
   QListWidget *m_pins = nullptr;
   QLabel *m_stats = nullptr, *m_pill = nullptr;
   QLabel *m_dSym = nullptr, *m_dName = nullptr, *m_dPrice = nullptr, *m_dStats = nullptr;
   std::vector<std::string> m_shown;
   std::string m_searchPending;
   int m_sortCol = -1;
   bool m_sortDesc = true;
   bool m_paused = false;
   bool m_autoSelected = false;
   double m_maxP = 15.0, m_minVol = 200000;
   int m_interval = 10;
};

// ============================================================================
//  headless probes  -  the only way to verify a GUI nobody is looking at
// ============================================================================

static int runSearch(const std::string &term)
{
   Http http;
   std::string body;
   long st = 0;
   const std::string url = "https://query1.finance.yahoo.com/v1/finance/search?quotesCount=10&newsCount=0&q=" + urlenc(term);
   if (!http.get(url, body, &st, 20)) { std::printf("search failed: HTTP %ld\n", st); return 1; }
   json::V root = json::parse(body);
   const json::V &quotes = root["quotes"];
   int n = 0;
   for (size_t i = 0; i < quotes.size(); ++i) {
      const std::string sym = quotes[i]["symbol"].text();
      const std::string type = quotes[i]["quoteType"].text();
      if (sym.empty() || (!type.empty() && type != "EQUITY" && type != "ETF")) continue;
      std::string nm = quotes[i]["shortname"].text();
      if (nm.empty()) nm = quotes[i]["longname"].text();
      if (junkName(nm)) continue;
      std::printf("%-8s %-10s %s\n", sym.c_str(), type.c_str(), nm.c_str());
      ++n;
   }
   std::printf("%d results for \"%s\"\n", n, term.c_str());
   return n > 0 ? 0 : 1;
}

static int runSelftest(double maxP, double minVol, int interval)
{
   Engine e;
   e.setFilters(maxP, minVol, interval);
   e.start();
   const bool got = e.waitFirstBatch(40000);
   const View v = e.view();
   e.stop();

   std::printf("universe        : %zu symbols\n", v.universe.size());
   std::printf("first batch     : %zu symbols\n", v.batch.size());
   std::printf("quotes received : %zu rows\n", v.rows.size());
   int live = 0;
   for (const auto &kv : v.rows) if (kv.second.live) ++live;
   std::printf("live rows       : %d\n", live);
   int shown = 0;
   for (const auto &s : v.batch) {
      auto it = v.rows.find(s);
      if (it == v.rows.end() || !it->second.live) continue;
      if (shown++ >= 5) break;
      std::printf("  %-6s %-28.28s %8.2f  %+6.2f%%  vol %s\n", s.c_str(), it->second.name.c_str(),
                  it->second.price, it->second.chgPct, fmt_money(it->second.vol).c_str());
   }
   if (!v.error.empty()) std::printf("error           : %s\n", v.error.c_str());
   const bool ok = got && v.universe.size() > 20 && live >= 5;
   std::printf("%s\n", ok ? "SELFTEST OK" : "SELFTEST FAILED");
   return ok ? 0 : 1;
}

static int runProbe(double maxP, double minVol, int interval, int seconds)
{
   Engine e;
   e.setFilters(maxP, minVol, interval);
   e.start();
   const long long end = nowSec() + seconds;
   int lastBatch = -1;
   while (nowSec() < end) {
      const View v = e.view();
      if (v.batchIndex != lastBatch) {
         lastBatch = v.batchIndex;
         int live = 0;
         for (const auto &s : v.batch) {
            auto it = v.rows.find(s);
            if (it != v.rows.end() && it->second.live) ++live;
         }
         int fresh = 0, ever = 0;
         for (const auto &kv : v.rows) {
            if (kv.second.live) ++ever;
            if (kv.second.seen > 0 && nowSec() - kv.second.seen <= (long long)v.interval + 3) ++fresh;
         }
         std::printf("t=%3llds  batch %d/%d  shown=%zu  live-in-batch=%d  rows-quoted-this-tick=%d  ever-quoted=%d  status=%s\n",
                     (long long)(seconds - (end - nowSec())), v.batchIndex, v.batchCount,
                     v.batch.size(), live, fresh, ever, v.status.c_str());
         std::fflush(stdout);
      }
      sleepMs(150);
   }
   const View v = e.view();
   e.stop();
   std::printf("rows tracked: %zu   universe: %zu   batches: %d\n", v.rows.size(), v.universe.size(),
               v.batchCount);
   return 0;
}

// ============================================================================
//  main  -  arguments are parsed BEFORE QApplication, which otherwise reorders
//  or eats custom flags and the app silently runs interactively instead.
// ============================================================================

struct Args {
   double maxP = 15.0;
   double minVol = 200000;
   int interval = 10;
   std::string theme;
   std::string shot;
   std::string search;
   std::string xlsxPath;
   std::string pdfPath;
   std::vector<std::string> pins;
   int probe = 0;
   bool selftest = false;
   bool listThemes = false;
   bool help = false;
};

static void usage()
{
   std::printf(
      "CheapScan Stream - live sub-$15 scanner (CopperSpice 2.1)\n\n"
      "  --max <price>        only symbols at or below this price (default 15)\n"
      "  --minvol <n>         minimum daily volume (default 200000)\n"
      "  --interval <sec>     rotation cadence in seconds (default 10)\n"
      "  --theme <name>       start with a theme from gui/themes\n"
      "  --list-themes        print available themes\n"
      "  --selftest           fetch universe + one batch, print counts, exit\n"
      "  --probe <sec>        run the stream headless for N seconds, print each rotation\n"
      "  --shot <file.png>    render the window offscreen and save a screenshot\n"
      "  --search <term>      query Yahoo search and print matching tickers\n"
      "  --pins A,B,C         start with these symbols pinned\n"
      "  --export-xlsx FILE   fetch one batch, write an .xlsx report, exit\n"
      "  --export-pdf FILE    fetch one batch, write a .pdf report, exit\n");
}

static int listThemesAndExit()
{
   int argc0 = 1;
   char arg0[] = "cheapscan-stream";
   char *argv0[] = { arg0, nullptr };
   QCoreApplication app(argc0, argv0);
   const QDir d(themeDir());
   QStringList files = d.entryList(QStringList() << "*.qss", QDir::Files, QDir::Name);
   for (int i = 0; i < files.size(); ++i)
      std::printf("%s\n", QFileInfo(files.at(i)).completeBaseName().toStdString().c_str());
   return 0;
}

int main(int argc, char **argv)
{
   Args a;
   for (int i = 1; i < argc; ++i) {
      const std::string k = argv[i];
      auto next = [&](const char *name) -> std::string {
         if (i + 1 >= argc) { std::fprintf(stderr, "%s needs a value\n", name); std::exit(2); }
         return argv[++i];
      };
      if (k == "--max") a.maxP = std::atof(next("--max").c_str());
      else if (k == "--minvol") a.minVol = std::atof(next("--minvol").c_str());
      else if (k == "--interval") a.interval = std::atoi(next("--interval").c_str());
      else if (k == "--theme") a.theme = next("--theme");
      else if (k == "--shot") a.shot = next("--shot");
      else if (k == "--search") a.search = next("--search");
      else if (k == "--export-xlsx") a.xlsxPath = next("--export-xlsx");
      else if (k == "--export-pdf") a.pdfPath = next("--export-pdf");
      else if (k == "--pins") {
         std::string list = next("--pins"), cur;
         for (size_t i = 0; i <= list.size(); ++i) {
            if (i == list.size() || list[i] == ',') { if (!cur.empty()) a.pins.push_back(cur); cur.clear(); }
            else cur += list[i];
         }
      }
      else if (k == "--probe") a.probe = std::atoi(next("--probe").c_str());
      else if (k == "--selftest") a.selftest = true;
      else if (k == "--list-themes") a.listThemes = true;
      else if (k == "--help" || k == "-h") a.help = true;
      else { std::fprintf(stderr, "unknown flag %s\n", k.c_str()); return 2; }
   }
   if (a.help) { usage(); return 0; }
   if (a.listThemes) return listThemesAndExit();

   if (!a.search.empty()) return runSearch(a.search);
   if (!a.xlsxPath.empty() || !a.pdfPath.empty()) {
      Engine e;
      e.setFilters(a.maxP, a.minVol, a.interval);
      e.start();
      const bool got = e.waitFirstBatch(45000);
      const View v = e.view();
      e.stop();
      const std::string gen = isoNow();
      int rc = got ? 0 : 3;
      if (!a.xlsxPath.empty()) {
         const bool ok = writeXlsx(a.xlsxPath, streamSheet(v, gen), allQuotedSheet(v), settingsSheet(v, gen));
         std::printf("xlsx %s: %s (%zu rows)\n", ok ? "written" : "FAILED", a.xlsxPath.c_str(), v.batch.size());
         if (!ok) rc = 1;
      }
      if (!a.pdfPath.empty()) {
         const bool ok = writePdfReport(a.pdfPath, v, gen);
         std::printf("pdf  %s: %s (%zu rows)\n", ok ? "written" : "FAILED", a.pdfPath.c_str(), v.batch.size());
         if (!ok) rc = 1;
      }
      return rc;
   }
   if (a.selftest) return runSelftest(a.maxP, a.minVol, a.interval);
   if (a.probe > 0) return runProbe(a.maxP, a.minVol, a.interval, a.probe);

   QApplication app(argc, argv);
   QFont base = app.font();
   base.setPointSize(9);
   app.setFont(base);

   StreamWindow w(a.maxP, a.minVol, a.interval, qs(a.theme));
   for (const auto &p : a.pins) w.pinSymbol(p);
   if (!a.shot.empty()) { w.shot(qs(a.shot)); return 0; }
   w.show();
   return app.exec();
}
