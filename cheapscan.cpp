// ============================================================================
//  cheapscan - find cheap stocks, test them against a reconstructed Buffett
//              standard, and say plainly whether to hold or pass.
//
//  Build (MSYS2 mingw64, PATH must include the mingw bin dir):
//      export PATH="/c/msys64/mingw64/bin:$PATH"
//      g++ -std=c++17 -O2 cheapscan.cpp -o cheapscan.exe \
//          -I/msys64/mingw64/include -L/msys64/mingw64/lib -lcurl -static
//
//  Data sources:
//      Yahoo Finance   - primary quotes, fundamentals, screener universes
//      CNBC            - independent quote + fundamentals cross-check
//      Fox Business    - company identity and day direction (no price API exists;
//                        used only as corroboration and labelled as such)
//
//  WHAT THIS IS AND IS NOT
//      It screens. It measures. It does NOT know whether a business is good, whether
//      management is honest, or whether the moat is real - those are the things Buffett
//      actually does with his time, and no screen can do them for you. Every verdict
//      prints the criteria it counted, so you can see exactly why it said what it said
//      and disagree with specific lines rather than with a black box.
//
//      Not investment advice.
// ============================================================================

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
             int timeout = 20, bool json_accept = false) {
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

// terminal colour, disabled when redirected
static bool use_colour() {
    static int cached = -1;
    if (cached < 0) {
#ifdef _WIN32
        HANDLE h = GetStdHandle(STD_OUTPUT_HANDLE);
        DWORD mode = 0;
        cached = (h != INVALID_HANDLE_VALUE && GetConsoleMode(h, &mode)) ? 1 : 0;
#else
        cached = isatty(fileno(stdout)) ? 1 : 0;
#endif
    }
    return cached == 1;
}
enum class C { Reset, Bold, Dim, Red, Green, Yellow, Blue, Cyan, Grey };
static std::string col(C c) {
    if (!use_colour()) return "";
    switch (c) {
        case C::Bold:   return "\033[1m";
        case C::Dim:    return "\033[2m";
        case C::Red:    return "\033[31m";
        case C::Green:  return "\033[32m";
        case C::Yellow: return "\033[33m";
        case C::Blue:   return "\033[34m";
        case C::Cyan:   return "\033[36m";
        case C::Grey:   return "\033[90m";
        default:        return "\033[0m";
    }
}

// ============================================================================
//  DATA SOURCES
//     Yahoo  - primary: chart quote, quoteSummary fundamentals, screener universe
//     CNBC   - independent quote + fundamentals for cross-check
//     Fox    - identity + day direction only (no price API exists)
// ============================================================================

struct Quote {
    std::string symbol, name, currency, exchange, instrument_type;
    double price = 0, prev_close = 0, change = 0, change_pct = 0;
    double day_high = 0, day_low = 0, volume = 0, avg_volume = 0;
    double week52_high = 0, week52_low = 0;
    long long market_time = 0;
    bool ok = false;
    std::string source;
};

struct Fundamentals {
    std::string symbol, name, sector, industry;
    double market_cap = 0;
    double pe = 0, forward_pe = 0, peg = 0, pb = 0, ps = 0;
    double eps = 0, eps_forward = 0;
    double roe = 0, roa = 0;
    double gross_margin = 0, op_margin = 0, net_margin = 0;
    double debt_to_equity = 0, current_ratio = 0, quick_ratio = 0;
    double revenue = 0, revenue_growth = 0;
    double net_income = 0, earnings_growth = 0;
    double free_cashflow = 0, operating_cashflow = 0;
    double total_cash = 0, total_debt = 0;
    double dividend_yield = 0, payout_ratio = 0;
    double beta = 0;
    double book_value = 0;
    double shares_out = 0;
    bool have_pe = false, have_pb = false, have_roe = false, have_fcf = false;
    bool have_margin = false, have_debt = false, have_growth = false;
    double expense_ratio = 0;    // % per year, ETF/bond funds only
    double fund_assets = 0;      // total net assets for a fund
    double growth_capped = 0;   // set when the raw figure was absurd
    std::vector<std::string> missing;   // names of metrics that were absent
    bool ok = false;
};

static const char* Y_CHART =
    "https://query1.finance.yahoo.com/v8/finance/chart/%s"
    "?range=5y&interval=1d&events=div%%2Csplit";

static const char* Y_QUOTE_SUMMARY =
    "https://query1.finance.yahoo.com/v10/finance/quoteSummary/%s"
    "?modules=price,summaryDetail,defaultKeyStatistics,financialData,fundProfile,assetProfile"
    "&crumb=%s";

// Predefined screener universes that work unauthenticated. Measured earlier on this
// machine: deep_value / week_52_low / week_52_high do NOT exist (404), and a custom
// screener POST returns 401. These are the ones that actually return data.
static const char* Y_SCREENER =
    "https://query1.finance.yahoo.com/v1/finance/screener/predefined/saved"
    "?scrIds=%s&count=%d&start=0&formatted=false";

struct Yahoo {
    Http& http;
    std::string crumb;
    bool have_crumb = false;

    explicit Yahoo(Http& h) : http(h) {}

    // The crumb handshake. Both hosts must be seeded: fc.yahoo.com returns 404 but is the
    // host that sets the cookie the crumb endpoint checks. Breaking on the first success
    // only hits finance.yahoo.com and every authed call then 401s.
    bool auth() {
        if (have_crumb) return true;
        std::string sink;
        http.get("https://fc.yahoo.com", sink, nullptr, 15);
        http.get("https://finance.yahoo.com", sink, nullptr, 15);
        std::string c;
        long st = 0;
        if (http.get("https://query1.finance.yahoo.com/v1/test/getcrumb", c, &st, 15)) {
            // a real crumb is short and has no braces; an error body is JSON
            if (!c.empty() && c.find('{') == std::string::npos && c.size() < 40) {
                crumb = c;
                have_crumb = true;
            }
        }
        return have_crumb;
    }

    static std::string enc_sym(const std::string& s) {
        // ^ must be %5E for index symbols
        return urlenc(s);
    }

    std::optional<Quote> quote(const std::string& sym) {
        char url[512];
        std::snprintf(url, sizeof url, Y_CHART, enc_sym(sym).c_str());
        std::string body;
        long st = 0;
        if (!http.get(url, body, &st)) return std::nullopt;
        json::V d = json::parse(body);
        const json::V& res = d["chart"]["result"];
        if (res.size() == 0) return std::nullopt;
        const json::V& r0 = res[0];
        const json::V& meta = r0["meta"];

        Quote q;
        q.symbol = sym;
        q.currency = meta["currency"].text();
        q.exchange = meta["exchangeName"].text();
        q.instrument_type = meta["instrumentType"].text();
        meta["regularMarketPrice"].num(q.price);
        q.name = meta["longName"].text();
        if (q.name.empty()) q.name = meta["shortName"].text();
        double t = 0;
        if (meta["regularMarketTime"].num(t)) q.market_time = static_cast<long long>(t);
        meta["previousClose"].num(q.prev_close);
        meta["regularMarketDayHigh"].num(q.day_high);
        meta["regularMarketDayLow"].num(q.day_low);
        meta["regularMarketVolume"].num(q.volume);
        meta["fiftyTwoWeekHigh"].num(q.week52_high);
        meta["fiftyTwoWeekLow"].num(q.week52_low);
        if (q.prev_close > 0 && q.price > 0) {
            q.change = q.price - q.prev_close;
            q.change_pct = q.change / q.prev_close * 100.0;
        }
        q.ok = q.price > 0;
        q.source = "Yahoo";
        return q.ok ? std::optional<Quote>(q) : std::nullopt;
    }

    std::optional<Fundamentals> fundamentals(const std::string& sym) {
        if (!auth()) return std::nullopt;
        auto fetch = [this, &sym](std::string& body) -> bool {
            char url[768];
            std::snprintf(url, sizeof url, Y_QUOTE_SUMMARY, enc_sym(sym).c_str(),
                          crumb.c_str());
            long st = 0;
            if (!http.get(url, body, &st)) return false;
            // a 401 body is JSON describing an invalid crumb - treat it as failure so the
            // retry path runs instead of silently returning an empty parse.
            if (body.find("Invalid Crumb") != std::string::npos) return false;
            return true;
        };

        std::string body;
        bool got = fetch(body);
        if (!got) {
            // Crumbs expire mid-run. Drop it, re-handshake, and try once more before
            // giving up - otherwise symbols late in a long scan silently lose their
            // fundamentals, which reads as "no data" rather than "rate-limited".
            have_crumb = false;
            crumb.clear();
            if (auth()) got = fetch(body);
        }
        if (!got) return std::nullopt;
        json::V d = json::parse(body);
        const json::V& res = d["quoteSummary"]["result"];
        if (res.size() == 0) return std::nullopt;
        const json::V& r0 = res[0];

        Fundamentals f;
        f.symbol = sym;
        const json::V& price = r0["price"];
        const json::V& sd = r0["summaryDetail"];
        const json::V& ks = r0["defaultKeyStatistics"];
        const json::V& fd = r0["financialData"];

        f.name = price["longName"].text();
        if (f.name.empty()) f.name = price["shortName"].text();
        if (f.name.empty()) f.name = sym;

        auto raw = [](const json::V& v, double& dst) {
            if (!v.isObj()) return false;
            return v["raw"].num(dst);
        };
        auto note = [&f](const char* what) { f.missing.push_back(what); };

        // market cap
        if (!raw(price["marketCap"], f.market_cap)) {
            double mc = 0;
            if (price["marketCap"].num(mc)) f.market_cap = mc;
            else note("market cap");
        }

        // trailing P/E - Yahoo returns 0, not null, for ratios that do not apply.
        // A P/B of exactly 0 written straight into a report reads as "cheapest stock on
        // Earth", so treat 0 as missing.
        if (raw(sd["trailingPE"], f.pe) && f.pe > 0) f.have_pe = true;
        else note("trailing P/E");
        raw(sd["forwardPE"], f.forward_pe);
        if (!(f.forward_pe > 0)) { raw(ks["forwardPE"], f.forward_pe); }
        if (raw(ks["priceToBook"], f.pb) && f.pb > 0) f.have_pb = true;
        else note("price/book");
        raw(sd["priceToSalesTrailing12Months"], f.ps);
        raw(ks["pegRatio"], f.peg);

        // EPS
        // trailing EPS: defaultKeyStatistics first, then financialData as a fallback.
        if (!raw(ks["trailingEps"], f.eps) || std::fabs(f.eps) < 1e-9) {
            raw(fd["trailingEps"], f.eps);
        }
        raw(ks["forwardEps"], f.eps_forward);

        // returns and margins - Yahoo reports these as fractions (0.25 = 25%)
        if (raw(fd["returnOnEquity"], f.roe)) { f.roe *= 100.0; f.have_roe = true; }
        else note("return on equity");
        if (raw(fd["returnOnAssets"], f.roa)) f.roa *= 100.0;
        if (raw(fd["grossMargins"], f.gross_margin)) { f.gross_margin *= 100.0; f.have_margin = true; }
        if (raw(fd["operatingMargins"], f.op_margin)) { f.op_margin *= 100.0; f.have_margin = true; }
        if (raw(fd["profitMargins"], f.net_margin)) { f.net_margin *= 100.0; f.have_margin = true; }
        if (!f.have_margin) note("profit margins");

        // balance sheet
        if (raw(fd["debtToEquity"], f.debt_to_equity)) { f.have_debt = true; }
        else note("debt/equity");   // Yahoo gives this already x100 (percent)
        raw(fd["currentRatio"], f.current_ratio);
        raw(fd["quickRatio"], f.quick_ratio);
        raw(fd["totalCash"], f.total_cash);
        raw(fd["totalDebt"], f.total_debt);

        // growth
        if (raw(fd["revenueGrowth"], f.revenue_growth)) { f.revenue_growth *= 100.0; f.have_growth = true; }
        if (raw(fd["earningsGrowth"], f.earnings_growth)) {
            f.earnings_growth *= 100.0;
            // A growth rate above 100% is usually a low base year - a write-off, a
            // tax benefit, a one-off charge - rather than a business compounding at
            // that rate. Cap it and flag it instead of printing a fantasy number.
            if (f.earnings_growth > 100.0) { f.growth_capped = f.earnings_growth;
                                             f.earnings_growth = 100.0; }
            if (f.earnings_growth < -100.0) f.earnings_growth = -100.0;
            f.have_growth = true;
        }
        if (!f.have_growth) note("growth");

        // cash flow - the one Buffett actually cares about (owner earnings)
        if (raw(fd["freeCashflow"], f.free_cashflow) && f.free_cashflow != 0) f.have_fcf = true;
        else note("free cash flow");
        raw(fd["operatingCashflow"], f.operating_cashflow);
        raw(fd["totalRevenue"], f.revenue);

        // net income is not in financialData; approximate from margin x revenue
        if (f.revenue > 0 && f.net_margin != 0) f.net_income = f.revenue * (f.net_margin / 100.0);

        raw(sd["dividendYield"], f.dividend_yield);
        if (f.dividend_yield > 1.0) { /* some feeds give percent */ }
        else f.dividend_yield *= 100.0;
        raw(sd["payoutRatio"], f.payout_ratio);
        if (f.payout_ratio > 0 && f.payout_ratio <= 1.5) f.payout_ratio *= 100.0;

        raw(ks["beta"], f.beta);
        if (!(f.beta > 0)) raw(sd["beta"], f.beta);
        raw(ks["bookValue"], f.book_value);
        raw(ks["sharesOutstanding"], f.shares_out);

        // Expense ratio lives in fundProfile for funds, under feesExpensesInvestment.
        //
        // Yahoo returns annualReportExpenseRatio as a FRACTION (0.0003 = 0.03%) but also
        // ships a formatted string ("0.03%"). Guessing units from the magnitude is unsafe:
        // an earlier version only converted values above 0.0005, so VTI's 0.0003 slipped
        // through unconverted, printed as "0.000%", and scored a PASS against "<= 0.20%".
        // That turned a missing conversion into a confident BUY on one meaningless test.
        // Prefer Yahoo's own formatted string; fall back to x100, which is the documented
        // unit for this field.
        auto read_ratio = [](const json::V& node, double& out) -> bool {
            if (!node.isObj()) return false;
            // 1. the human-readable form is authoritative when present
            std::string fm = node["fmt"].text();
            if (!fm.empty()) {
                const char* p = fm.c_str();
                while (*p && !(isdigit(static_cast<unsigned char>(*p)) || *p == '-')) ++p;
                double pct = std::atof(p);
                if (pct > 0) { out = pct; return true; }
            }
            // 2. otherwise the raw value is a fraction
            double rv = 0;
            if (!node["raw"].num(rv)) return false;
            if (!(rv > 0)) return false;
            out = rv * 100.0;
            return true;
        };

        const json::V& fp = r0["fundProfile"];
        if (fp.isObj()) {
            double er = 0;
            if (!read_ratio(fp["feesExpensesInvestment"]["annualReportExpenseRatio"], er))
                read_ratio(fp["feesExpensesInvestment"]["netExpRatio"], er);
            if (er > 0 && er < 25.0) f.expense_ratio = er;   // reject nonsense values
            double fa = 0;
            if (fp["totalAssets"].isObj()) fp["totalAssets"]["raw"].num(fa);
            else fp["totalAssets"].num(fa);
            if (fa > 0) f.fund_assets = fa;
        }
        // Sector lives in assetProfile, NOT in price - price has no sector field at all,
        // which is why every REIT whose name lacks the literal word "reit" (Prologis,
        // Simon Property) was silently classified as a common stock.
        f.sector = price["sector"].text();
        if (f.sector.empty()) f.sector = r0["assetProfile"]["sector"].text();
        f.industry = price["industry"].text();
        if (f.industry.empty()) f.industry = r0["assetProfile"]["industry"].text();

        // Validity check. A fund has no P/E, no P/B and no ROE by design, so requiring one
        // of those rejected every ETF as "no fundamentals" - including ones we had a
        // perfectly good expense ratio for. A fund is valid if we got ANY usable field.
        f.ok = f.have_pe || f.have_pb || f.have_roe || f.have_margin ||
               f.expense_ratio > 0 || f.dividend_yield > 0 || f.market_cap > 0;
        return f.ok ? std::optional<Fundamentals>(f) : std::nullopt;
    }

    // universe discovery - this is the "find cheap stocks" half
    struct Candidate {
        std::string symbol, name;
        double price = 0, pe = 0, forward_pe = 0, pb = 0;
        double market_cap = 0, eps = 0, book_value = 0;
        double week52_high = 0, week52_low = 0;
        double volume = 0;
    };

    std::vector<Candidate> screen(const std::string& scr_id, int count = 100) {
        char url[512];
        std::snprintf(url, sizeof url, Y_SCREENER, scr_id.c_str(), count);
        std::string body;
        long st = 0;
        std::vector<Candidate> out;
        if (!http.get(url, body, &st)) return out;
        json::V d = json::parse(body);
        const json::V& qs = d["finance"]["result"][0]["quotes"];
        for (size_t i = 0; i < qs.size(); ++i) {
            const json::V& q = qs[i];
            Candidate c;
            c.symbol = q["symbol"].text();
            c.name = q["shortName"].text();
            if (c.name.empty()) c.name = q["longName"].text();
            q["regularMarketPrice"].num(c.price);
            q["trailingPE"].num(c.pe);
            q["forwardPE"].num(c.forward_pe);
            q["priceToBook"].num(c.pb);
            q["marketCap"].num(c.market_cap);
            q["epsTrailingTwelveMonths"].num(c.eps);
            q["bookValue"].num(c.book_value);
            q["fiftyTwoWeekHigh"].num(c.week52_high);
            q["fiftyTwoWeekLow"].num(c.week52_low);
            q["regularMarketVolume"].num(c.volume);
            if (!c.symbol.empty() && c.price > 0) out.push_back(c);
        }
        return out;
    }

    // ---- free-text search across stocks, ETFs, index funds, bonds, REITs, commodities ----
    // Yahoo's search endpoint is the only unauthenticated way to look a name up rather than
    // guess a ticker. It returns the asset type for each hit, which is what lets us filter
    // to "index funds only" or "bonds only" without a separate database.
    struct Hit {
        std::string symbol, name, exch, type;   // type = EQUITY / ETF / MUTUALFUND / INDEX ...
    };

    std::vector<Hit> search(const std::string& query, int count = 25) {
        std::vector<Hit> out;
        if (query.empty()) return out;
        std::string url = "https://query1.finance.yahoo.com/v1/finance/search?q=" +
                          urlenc(query) + "&quotesCount=" + std::to_string(count) +
                          "&newsCount=0&enableFuzzyQuery=false&quotesQueryId=tss_match_phrase_query";
        std::string body;
        long st = 0;
        if (!http.get(url, body, &st)) return out;
        json::V d = json::parse(body);
        const json::V& qs = d["quotes"];
        for (size_t i = 0; i < qs.size(); ++i) {
            const json::V& q = qs[i];
            Hit h;
            h.symbol = q["symbol"].text();
            h.name = q["shortname"].text();
            if (h.name.empty()) h.name = q["longname"].text();
            h.exch = q["exchDisp"].text();
            h.type = q["quoteType"].text();
            if (h.type.empty()) h.type = q["typeDisp"].text();
            if (!h.symbol.empty()) out.push_back(h);
        }
        return out;
    }
};

// ---------------------------------------------------------------------------
//  CNBC  -  the second source. Useful because it carries fundamentals that Yahoo
//  sometimes omits, and because a disagreement between the two is itself a finding.
// ---------------------------------------------------------------------------

struct CNBC {
    Http& http;
    explicit CNBC(Http& h) : http(h) {}

    struct Row {
        std::string symbol, name;
        double last = 0, change = 0, change_pct = 0;
        double pe = 0, fpe = 0, eps = 0, feps = 0, beta = 0;
        double dividend = 0, div_yield = 0;
        std::string mktcap;
        bool ok = false;
    };

    // requestMethod=quick is the multi-symbol call. fund=1 adds fundamentals.
    // A browser UA is MANDATORY - a library UA gets HTTP 403.
    std::vector<Row> quick(const std::vector<std::string>& syms) {
        std::vector<Row> out;
        if (syms.empty()) return out;
        std::string joined;
        for (size_t i = 0; i < syms.size(); ++i) {
            if (i) joined += "%7C";
            joined += urlenc(syms[i]);
        }
        std::string url =
            "https://quote.cnbc.com/quote-html-webservice/quote.htm?symbols=" + joined +
            "&requestMethod=quick&noform=1&partnerId=2&fund=1&exthrs=1&output=json";
        std::string body;
        long st = 0;
        if (!http.get(url, body, &st)) return out;
        json::V d = json::parse(body);
        json::V qq = d["QuickQuoteResult"]["QuickQuote"];
        if (qq.size() == 0) {
            // a single result comes back as an object, not an array
            qq = d["QuickQuoteResult"]["QuickQuote"];
        }
        auto one = [&out](const json::V& q) {
            Row r;
            r.symbol = q["symbol"].text();
            r.name = q["name"].text();
            if (r.name.empty()) r.name = q["shortName"].text();
            std::string s;
            s = q["last"].text();       if (!s.empty()) r.last = std::atof(s.c_str());
            s = q["change"].text();     if (!s.empty()) r.change = std::atof(s.c_str());
            s = q["change_pct"].text(); if (!s.empty()) r.change_pct = std::atof(s.c_str());
            s = q["pe"].text();         if (!s.empty()) r.pe = std::atof(s.c_str());
            s = q["fpe"].text();        if (!s.empty()) r.fpe = std::atof(s.c_str());
            s = q["eps"].text();        if (!s.empty()) r.eps = std::atof(s.c_str());
            s = q["feps"].text();       if (!s.empty()) r.feps = std::atof(s.c_str());
            s = q["beta"].text();       if (!s.empty()) r.beta = std::atof(s.c_str());
            s = q["dividend"].text();   if (!s.empty()) r.dividend = std::atof(s.c_str());
            s = q["dividendyield"].text();
            if (!s.empty()) {
                r.div_yield = std::atof(s.c_str());
                if (s.find('%') != std::string::npos) { /* already percent */ }
            }
            r.mktcap = q["mktcapView"].text();
            r.ok = !r.symbol.empty();
            if (r.ok) out.push_back(r);
        };
        if (qq.isArr()) { for (size_t i = 0; i < qq.size(); ++i) one(qq[i]); }
        else if (qq.isObj()) one(qq);
        return out;
    }

    // restQuote carries a fuller fundamentals block for one symbol
    std::optional<Row> rest(const std::string& sym) {
        std::string url =
            "https://quote.cnbc.com/quote-html-webservice/restQuote/symbolType/symbol"
            "?symbols=" + urlenc(sym) +
            "&requestMethod=itv&fund=1&exthrs=1&events=1&noform=1&partnerId=2&output=json";
        std::string body;
        long st = 0;
        if (!http.get(url, body, &st)) return std::nullopt;
        json::V d = json::parse(body);
        json::V fq = d["FormattedQuoteResult"]["FormattedQuote"];
        if (fq.size() == 0) return std::nullopt;
        const json::V& q = fq[0];
        Row r;
        r.symbol = q["symbol"].text();
        r.name = q["name"].text();
        std::string s;
        s = q["last"].text();       if (!s.empty()) r.last = std::atof(s.c_str());
        s = q["change"].text();     if (!s.empty()) r.change = std::atof(s.c_str());
        s = q["change_pct"].text(); if (!s.empty()) r.change_pct = std::atof(s.c_str());
        s = q["pe"].text();         if (!s.empty()) r.pe = std::atof(s.c_str());
        s = q["fpe"].text();        if (!s.empty()) r.fpe = std::atof(s.c_str());
        s = q["eps"].text();        if (!s.empty()) r.eps = std::atof(s.c_str());
        s = q["feps"].text();       if (!s.empty()) r.feps = std::atof(s.c_str());
        s = q["beta"].text();       if (!s.empty()) r.beta = std::atof(s.c_str());
        r.mktcap = q["mktcapView"].text();
        s = q["dividendyield"].text();
        if (!s.empty()) r.div_yield = std::atof(s.c_str());
        r.ok = !r.symbol.empty();
        return r.ok ? std::optional<Row>(r) : std::nullopt;
    }
};

// ---------------------------------------------------------------------------
//  FOX BUSINESS  -  honest about what it can give.
//  There is no JSON quote API behind foxbusiness.com/quote. The page is ~430KB of
//  HTML with no embedded price object and no /api path, and every api.foxbusiness.com
//  guess returns the same landing page. What IS reliable:
//     - ld+json carries the company name and ticker (identity confirmation)
//     - the <title> carries the day's change, e.g. "AAPL Stock Price (-2.52) | ..."
//  So it is used as a third-party CORROBORATION, never as a price feed.
// ---------------------------------------------------------------------------

struct Fox {
    Http& http;
    explicit Fox(Http& h) : http(h) {}

    struct Row {
        std::string symbol, name;
        double title_change = 0;
        bool have_change = false;
        bool reachable = false;
        bool identity_confirmed = false;
    };

    Row check(const std::string& sym) {
        Row r;
        r.symbol = sym;
        std::string url = "https://www.foxbusiness.com/quote?stockTicker=" + urlenc(sym);
        std::string body;
        long st = 0;
        if (!http.get(url, body, &st, 20)) return r;
        r.reachable = (st == 200);

        // ld+json company block
        std::smatch m;
        std::regex ld(R"(<script[^>]*application/ld\+json[^>]*>(\{[^<]{0,1200}))");
        if (std::regex_search(body, m, ld)) {
            std::string blk = m[1];
            json::V d = json::parse(blk);
            std::string nm = d["name"].text();
            std::string tk = d["tickerSymbol"].text();
            if (!nm.empty()) r.name = nm;
            if (!tk.empty() && tk == sym) r.identity_confirmed = true;
        }
        // title change: "AAPL Stock Price (-2.52) | ..."
        std::regex ti(R"(<title>[^<()]*\(([-+]?[0-9]*\.?[0-9]+)\))");
        if (std::regex_search(body, m, ti)) {
            r.title_change = std::atof(std::string(m[1]).c_str());
            r.have_change = true;
        }
        return r;
    }
};

// ============================================================================
//  THE BUFFETT TEST
//
//  Reconstructed from Buffett's own writing rather than invented. Each criterion below
//  cites its basis, and every one is a number you can check. Deliberately NOT included,
//  because a screen cannot do them and pretending otherwise would be the worst kind of
//  false comfort:
//      - is the business understandable
//      - is the moat durable
//      - is management honest and able
//  Those are the questions Buffett actually spends his time on, and the verdict below
//  says so on every run.
// ============================================================================

struct Criterion {
    std::string name;      // what was tested
    std::string detail;    // the measured value
    std::string basis;     // why it matters / where the threshold comes from
    bool passed = false;
    bool tested = false;   // false when the data was missing
    double value = 0;
    double threshold = 0;
};

struct BuffettResult {
    std::vector<Criterion> criteria;
    int passed = 0;
    int failed = 0;
    int untested = 0;
    double score = 0;          // 0-100 over tested criteria
    double intrinsic = 0;      // owner-earnings based value per share
    double margin_of_safety = 0;
    bool has_intrinsic = false;
    std::string verdict;       // BUY AND HOLD | PASS
    std::vector<std::string> reasons;    // why it failed
    std::vector<std::string> strengths;
    std::vector<std::string> warnings;
};

// Owner earnings, capitalised. Buffett's own method: owner earnings discounted at the
// long-term government bond rate, with NO extra risk premium - he has said repeatedly he
// uses the risk-free rate and lets the certainty of the business be the margin of safety.
// Gordon growth: V = FCF0 * (1+g) / (r - g). Falls back to a no-growth perpetuity when
// growth is unknown or exceeds a sane bound.
static double intrinsic_value(double fcf_total, double growth, double discount,
                              double shares) {
    if (fcf_total <= 0 || shares <= 0) return 0;
    if (discount <= 0.02) discount = 0.045;
    double g = growth;
    if (!std::isfinite(g) || g < 0) g = 0;
    if (g > discount - 0.02) g = std::max(0.0, discount - 0.02);   // cannot exceed discount
    double v = fcf_total * (1.0 + g) / (discount - g);
    return v / shares;
}

static BuffettResult buffett_test(const Quote& q, const Fundamentals& f,
                                  double treasury_10y, double growth_override,
                                  bool have_growth_override) {
    BuffettResult r;
    auto add = [&r](const std::string& n, const std::string& d, const std::string& b,
                    bool tested, bool pass, double val = 0, double thr = 0) {
        Criterion c;
        c.name = n; c.detail = d; c.basis = b;
        c.tested = tested; c.passed = pass; c.value = val; c.threshold = thr;
        r.criteria.push_back(c);
        if (!tested) ++r.untested;
        else if (pass) ++r.passed;
        else { ++r.failed; r.reasons.push_back(n + ": " + d); }
    };

    // ---- 1. return on equity > 15% ----
    // Buffett's most repeated single number. He wants a business that earns a high return
    // on the capital it retains, because that is what compounds.
    if (f.have_roe) {
        bool p = f.roe >= 15.0;
        add("Return on equity", pct(f.roe) + " (needs >= 15%)",
            "Buffett's stated threshold; a business earning under 15% on equity does not "
            "compound fast enough to be worth owning", true, p, f.roe, 15.0);
        if (p) r.strengths.push_back("Earns " + pct(f.roe) + " on equity");
    } else {
        add("Return on equity", "not reported", "Yahoo omitted it; CNBC may have it", false, false);
    }

    // ---- 2. long-term debt vs earnings ----
    // Buffett's explicit test in the 1980s letters: long-term debt should not exceed
    // five years of earnings, so a bad stretch does not hand the company to its lenders.
    if (f.have_debt && f.net_income > 0) {
        double years = (f.total_debt > 0 ? f.total_debt : 0) / f.net_income;
        bool p = years <= 5.0;
        char buf[96];
        std::snprintf(buf, sizeof buf, "%.1f years of earnings to clear total debt", years);
        add("Debt vs earnings", buf,
            "Buffett's own rule: long-term debt under 5x annual earnings. Above that a "
            "recession can transfer the business to the lenders", true, p, years, 5.0);
        if (p) r.strengths.push_back("Debt clears in " + std::to_string(static_cast<int>(std::ceil(years))) + " years of earnings");
    } else if (f.have_debt) {
        // debt/equity reported but no earnings to compare against
        bool p = f.debt_to_equity <= 100.0;
        add("Debt vs equity", pct(f.debt_to_equity, 0) + " debt/equity (needs <= 100%)",
            "Fallback test when net income is unavailable", true, p,
            f.debt_to_equity, 100.0);
    } else {
        add("Debt vs earnings", "not reported", "cannot test leverage without it", false, false);
    }

    // ---- 3. profit margin ----
    // High margins are the visible footprint of pricing power. Buffett buys pricing power.
    if (f.have_margin) {
        bool p = f.net_margin >= 10.0;
        add("Net profit margin", pct(f.net_margin) + " (needs >= 10%)",
            "High margins are the readable evidence of pricing power - the thing that lets "
            "a company raise prices without losing customers", true, p, f.net_margin, 10.0);
        if (p) r.strengths.push_back("Keeps " + pct(f.net_margin) + " of every sales dollar");
    } else {
        add("Net profit margin", "not reported", "cannot assess pricing power", false, false);
    }

    // ---- 4. free cash flow positive ----
    // Buffett's "owner earnings". Accounting profit can be manufactured; cash cannot.
    if (f.have_fcf) {
        bool p = f.free_cashflow > 0;
        add("Free cash flow", fmt_money(f.free_cashflow) + " (needs > 0)",
            "Owner earnings. Reported profit can be managed; cash either arrives or it "
            "does not", true, p, f.free_cashflow, 0);
        if (p) r.strengths.push_back("Generates " + fmt_money(f.free_cashflow) + " of real cash");
    } else {
        add("Free cash flow", "not reported", "cannot verify owner earnings", false, false);
    }

    // ---- 5. earnings growth ----
    // Not a Buffett threshold per se, but a business that is shrinking is not what he buys.
    double g = 0;
    bool have_g = false;
    if (have_growth_override) { g = growth_override; have_g = true; }
    else if (f.have_growth) { g = f.earnings_growth; have_g = true; }

    if (have_g) {
        bool p = g > 0;
        add("Earnings growth", pct(g) + " (needs > 0%)",
            "A business whose earnings are shrinking is not compounding - Buffett buys "
            "growth that already exists rather than growth he hopes for", true, p, g, 0);
        if (p) r.strengths.push_back("Earnings growing " + pct(g));
    } else {
        add("Earnings growth", "not reported", "cannot assess direction", false, false);
    }

    // ---- 6. current ratio ----
    if (f.current_ratio > 0) {
        bool p = f.current_ratio >= 1.0;
        add("Current ratio", std::to_string(f.current_ratio).substr(0, 4) + " (needs >= 1.0)",
            "Short-term bills covered by short-term assets; below 1.0 the company is "
            "borrowing to make payroll", true, p, f.current_ratio, 1.0);
    }

    // ---- 7. not a spread-sheet trap: sanity on the price itself ----
    if (q.price > 0 && q.week52_high > 0) {
        double off_high = (q.price / q.week52_high - 1.0) * 100.0;
        bool p = off_high > -60.0;
        char buf[96];
        std::snprintf(buf, sizeof buf, "%.0f%% below its 52-week high", -off_high);
        add("Not in freefall", buf,
            "A stock down more than 60% from its high is often down for a reason. Buffett "
            "buys wonderful businesses at fair prices, not broken ones cheaply", true, p,
            off_high, -60.0);
    }

    // ---- 8. margin of safety ----
    // The whole point. Everything above is business quality; this is price.
    double disc = treasury_10y > 2.0 ? treasury_10y / 100.0 : 0.045;
    if (f.have_fcf && f.shares_out > 0 && q.price > 0) {
        double iv = intrinsic_value(f.free_cashflow, have_g ? g / 100.0 : 0.0, disc,
                                    f.shares_out);
        if (iv > 0) {
            r.intrinsic = iv;
            r.has_intrinsic = true;
            r.margin_of_safety = (1.0 - q.price / iv) * 100.0;
            bool p = r.margin_of_safety >= 25.0;
            char buf[160];
            std::snprintf(buf, sizeof buf,
                          "$%.2f intrinsic vs $%.2f price (%.0f%% %s)",
                          iv, q.price, std::fabs(r.margin_of_safety),
                          r.margin_of_safety >= 0 ? "below" : "above");
            add("Margin of safety", buf,
                "Owner earnings capitalised at the 10-year Treasury rate, then demanding "
                "25% off that value. Buffett's margin of safety is the entire reason he "
                "survives being wrong some of the time", true, p, r.margin_of_safety, 25.0);
            if (p) r.strengths.push_back("Trades " + pct(std::fabs(r.margin_of_safety), 0) +
                                         " below owner-earnings value");
        } else {
            add("Margin of safety", "intrinsic value not computable",
                "free cash flow or share count unusable", false, false);
        }
    } else {
        add("Margin of safety", "not computable",
            "needs positive free cash flow and a share count", false, false);
    }

    // ---- 9. is the trailing earnings figure REPEATABLE? ----
    // This is the trap that makes a cheap stock look cheaper than it is. If the forward P/E
    // sits well ABOVE the trailing P/E, the market is telling you the trailing earnings were
    // inflated by something non-recurring - an asset sale, a tax benefit, an insurance
    // reserve release - and will not repeat.
    //
    // Measured example that forced this rule: BCE screened at 4.22x trailing but 11.45x
    // forward, i.e. earnings expected to fall ~63%. Allstate: 4.97x trailing, 8.50x forward.
    // A screen that only reads trailing P/E calls both of them bargains.
    if (f.have_pe && f.forward_pe > 0) {
        double ratio = f.forward_pe / f.pe;
        char buf[192];
        std::snprintf(buf, sizeof buf,
                      "%.1fx trailing vs %.1fx forward (forward is %.0f%% higher)",
                      f.pe, f.forward_pe, (ratio - 1.0) * 100.0);
        bool p = ratio <= 1.25;
        add("Earnings repeatable", buf,
            "Buffett wants PREDICTABLE earnings. When the forward P/E sits well above the "
            "trailing one, the trailing figure was inflated by a one-off and will not repeat "
            "- the stock is not as cheap as it looks", true, p, ratio, 1.25);
        if (!p) {
            r.reasons.push_back(
                "Trailing earnings are probably not repeatable: the forward estimate implies "
                "a ~" + pct((1.0 - f.pe / f.forward_pe) * 100.0, 0) + " drop in earnings.");
        }
    } else if (f.have_pe) {
        add("Earnings repeatable", "no forward estimate available",
            "cannot tell whether the trailing earnings are repeatable - treat the P/E with "
            "suspicion", false, false);
    }

    // ---- 10. valuation sanity ----
    if (f.have_pe) {
        bool p = f.pe < 25.0;
        add("Trailing P/E", std::to_string(static_cast<int>(std::lround(f.pe))) +
            "x (needs < 25x)",
            "Buffett has bought above 20x sparingly and only for exceptional certainty. "
            "A high multiple leaves no room for being slightly wrong", true, p, f.pe, 25.0);
    }

    // ---- 10. dividend (not required, but a real signal) ----
    if (f.dividend_yield > 0) {
        bool p = f.payout_ratio <= 0 || f.payout_ratio <= 80.0;
        add("Dividend covered by earnings",
            f.payout_ratio > 0 ? (pct(f.payout_ratio, 0) + " payout") : ("yield " + pct(f.dividend_yield)),
            "A payout above 80% of earnings is usually a dividend that is about to be cut",
            true, p, f.payout_ratio, 80.0);
    }

    int tested = r.passed + r.failed;
    r.score = tested > 0 ? (100.0 * r.passed / tested) : 0.0;

    // ---- the verdict ----
    // Binary, because that is what was asked for, but derived from named criteria so it
    // can be argued with. Quantitative failings block a buy; missing data is called out
    // separately rather than silently treated as a pass.
    //
    // Non-repeatable earnings is a GATE, not just a counted failure: if the trailing
    // earnings were a one-off, then everything computed from them - margin of safety,
    // owner-earnings value, expected return - rests on a number that will not recur.
    bool earnings_repeatable = true;
    for (const auto& c : r.criteria) {
        if (c.name == "Earnings repeatable" && c.tested && !c.passed)
            earnings_repeatable = false;
    }

    bool critical_ok =
        (r.has_intrinsic && r.margin_of_safety >= 25.0) &&
        (f.have_roe ? f.roe >= 15.0 : false) &&
        (f.have_fcf && f.free_cashflow > 0) &&
        earnings_repeatable;

    // MINIMUM EVIDENCE GATE.
    // VTI once returned "1 passed / 0 failed / 1 untested - score 100/100 - BUY AND HOLD"
    // because the only test it could run was an expense ratio that had failed to convert
    // units and read as 0.000%. One test is not a verdict. Below four evaluated criteria
    // the tool declines to recommend rather than pretending thin data is a finding.
    const int kMinCriteria = 4;
    int tested_count = r.passed + r.failed;

    if (tested_count < kMinCriteria) {
        r.verdict = "PASS";
        char w[256];
        std::snprintf(w, sizeof w,
                      "Only %d criterion could be evaluated (need %d). There is not enough "
                      "data here for a recommendation either way - this is an abstention, "
                      "not a rejection.", tested_count, kMinCriteria);
        r.warnings.push_back(w);
    } else if (critical_ok && r.failed == 0) {
        r.verdict = "BUY AND HOLD";
    } else if (critical_ok && r.failed <= 1) {
        r.verdict = "BUY AND HOLD";
        r.warnings.push_back("One secondary criterion failed - see the list above.");
    } else {
        r.verdict = "PASS";
        if (!earnings_repeatable) {
            r.warnings.push_back(
                "Blocked on earnings quality, not price. The trailing earnings look inflated "
                "by a one-off, so the cheapness is an accounting artefact rather than a "
                "bargain - this is the trap a P/E screen is most likely to fall into.");
        }
    }

    if (r.untested > 0) {
        r.warnings.push_back(
            std::to_string(r.untested) + " criteria could not be tested because the data "
            "was missing. Those are NOT counted as passes, so a PASS verdict here may be "
            "harsher than the business deserves - check the missing figures by hand.");
    }
    if (!f.have_fcf) {
        r.warnings.push_back(
            "No free cash flow figure, so intrinsic value could not be computed. Without "
            "that there is no margin-of-safety test, and a buy cannot be justified on "
            "Buffett's own terms.");
    }
    return r;
}

// ============================================================================
//  GROWTH POTENTIAL AND TIME
// ============================================================================

struct Growth {
    double earnings_growth = 0;     // %/yr used
    double dividend_yield = 0;      // %
    double valuation_drag = 0;      // %/yr from P/E mean reversion
    double expected_return = 0;     // %/yr total
    double years_to_double = 0;     // at expected return
    double years_to_intrinsic = 0;  // price catching up to owner-earnings value
    double upside_pct = 0;          // to intrinsic
    double ten_year_multiple = 0;   // $1 becomes
    double cagr_10y = 0;
    double growth_used = 0;         // after clamping, the rate fed to the projection
    double growth_clamped_from = 0; // non-zero when the measured figure was clamped
    bool ok = false;
};

static Growth growth_potential(const Quote& q, const Fundamentals& f,
                               const BuffettResult& b, double years_hint) {
    Growth g;
    if (f.have_growth) g.earnings_growth = f.earnings_growth;
    g.dividend_yield = f.dividend_yield;
    if (!f.have_growth && !f.have_fcf) return g;

    // A ten-year projection cannot use a raw growth figure. Earnings growth measured off a
    // depressed base year can be +200% or more, and compounding that forward produces
    // absurdities ("expected return 62.9%/yr", "$1 becomes $1e79"). No business grows at
    // that rate for a decade. Clamp the PROJECTION input to something defensible while
    // still reporting the measured figure separately, and say when it was clamped.
    double proj_growth = g.earnings_growth;
    g.growth_clamped_from = 0;
    if (proj_growth > 25.0) { g.growth_clamped_from = proj_growth; proj_growth = 25.0; }
    if (proj_growth < -25.0) { g.growth_clamped_from = proj_growth; proj_growth = -25.0; }
    g.growth_used = proj_growth;

    // Valuation drag: if the P/E is far above a sustainable level, some of the future
    // earnings growth is given back as the multiple contracts. Buffett's returns have
    // come from earnings growth plus a stable multiple, not from multiple expansion.
    double pe = f.have_pe ? f.pe : 0;
    if (pe > 0) {
        double fair_pe = 18.0;
        double horizon = years_hint > 0 ? years_hint : 10.0;
        if (pe > fair_pe) {
            double total_contraction = fair_pe / pe;              // e.g. 18/35 = 0.514
            g.valuation_drag = (std::pow(total_contraction, 1.0 / horizon) - 1.0) * 100.0;
        }
    }
    g.expected_return = proj_growth + g.dividend_yield + g.valuation_drag;

    if (g.expected_return > 0) {
        g.years_to_double = std::log(2.0) / std::log(1.0 + g.expected_return / 100.0);
    }
    double r = g.expected_return / 100.0;
    if (r > -0.99) {
        g.ten_year_multiple = std::pow(1.0 + r, 10.0);
        g.cagr_10y = g.expected_return;
    }

    if (b.has_intrinsic && q.price > 0) {
        g.upside_pct = (b.intrinsic / q.price - 1.0) * 100.0;
        // If the price is below intrinsic value, "time to grow" means how long the market
        // plausibly takes to recognise it - assume it closes at the earnings growth rate.
        double rate = std::max(1.0, g.expected_return) / 100.0;
        if (b.intrinsic > q.price) {
            g.years_to_intrinsic = std::log(b.intrinsic / q.price) / std::log(1.0 + rate);
        } else {
            g.years_to_intrinsic = 0;   // already above; no upside to wait for
        }
    }
    g.ok = true;
    return g;
}


// ============================================================================
//  MULTI-ASSET LAYER
//
//  "Cheap and undervalued" means something different for every asset class, and a single
//  score across classes would be a lie dressed as a number. A gold ETF has no return on
//  equity. A Treasury has no moat. A REIT's earnings are an accounting fiction that
//  depreciation distorts, which is why the industry uses FFO.
//
//  So each class gets its OWN criteria set, and the verdict means the same thing in all of
//  them: "on the measurements that matter for THIS kind of asset, is it cheap and sound, or
//  is it not." The class is detected from the feed, never assumed.
// ============================================================================

enum class AssetClass {
    Equity,        // common stock - the full Buffett test
    BroadEtf,      // wide index fund - cheapness is the expense ratio
    SectorEtf,     // narrow thematic fund - expense + concentration
    Reit,          // real estate - FFO logic, high payout is normal
    BondFund,      // fixed income - real yield is the whole story
    Commodity,     // gold, oil, silver - no earnings, so no intrinsic value
    Crypto,        // explicitly outside this framework
    Unknown
};

static std::string class_name(AssetClass c) {
    switch (c) {
        case AssetClass::Equity:     return "Stock";
        case AssetClass::BroadEtf:   return "Broad index ETF";
        case AssetClass::SectorEtf:  return "Sector / thematic ETF";
        case AssetClass::Reit:       return "REIT";
        case AssetClass::BondFund:   return "Bond / fixed income";
        case AssetClass::Commodity:  return "Commodity";
        case AssetClass::Crypto:     return "Crypto";
        default:                     return "Unknown";
    }
}

// detect from the feed. Yahoo's chart meta carries instrumentType; sector and the name fill
// in the rest. Guessing wrong here would apply stock criteria to a bond fund and produce a
// verdict that looks authoritative and is meaningless.
static AssetClass classify(const std::string& sym, const std::string& instrument_type,
                           const std::string& sector, const std::string& name) {
    std::string it = instrument_type, nm = name, sec = sector;
    auto lower = [](std::string s) {
        for (auto& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        return s;
    };
    it = lower(it); nm = lower(nm); sec = lower(sec);

    if (it.find("cryptocurrency") != std::string::npos || nm.find("bitcoin") != std::string::npos)
        return AssetClass::Crypto;
    if (it.find("currency") != std::string::npos) return AssetClass::Unknown;

    // commodity proxies, by name - there is no earnings data to key off
    for (const char* k : {"gold", "silver", "oil", "natural gas", "commodity", "platinum",
                          "copper", "crude", "agricultur"}) {
        if (nm.find(k) != std::string::npos) return AssetClass::Commodity;
    }
    // REITs: Yahoo reports sector as "Real Estate" for most. The name is a weak signal -
    // plenty of REITs never use the word (Realty Income, Simon Property, Prologis) - so
    // check the fund name for "real estate" too, and accept "property" (singular covers
    // "properties" as a substring). Anything on the real-estate sector must be classified
    // as a REIT before the ETF branch runs, or VNQ lands in "broad index ETF".
    if (sec.find("real estate") != std::string::npos ||
        nm.find("real estate") != std::string::npos ||
        nm.find("reit") != std::string::npos ||
        nm.find("realty") != std::string::npos ||
        nm.find("property") != std::string::npos ||
        nm.find("storage") != std::string::npos)
        return AssetClass::Reit;
    // bond funds - check these BEFORE the ETF split, since a bond fund is also an ETF
    for (const char* k : {"bond", "treasury", "aggregate", "fixed income", "municipal",
                          "high yield", "tips", "t-bill", "ultra", "credit", "income fund"}) {
        if (nm.find(k) != std::string::npos) return AssetClass::BondFund;
    }
    if (it.find("etf") != std::string::npos || it.find("mutualfund") != std::string::npos) {
        // broad vs narrow. A fund that names an index family, a whole market, or a
        // capitalisation segment is broad; one that names a SECTOR is narrow. Size
        // segments (small/mid/large cap) belong to broad because they span every sector.
        for (const char* k : {"total", "s&p", "500", "index", "market", "world",
                              "international", "developed", "emerging", "all-cap", "blend",
                              "small cap", "small-cap", "mid cap", "mid-cap",
                              "large cap", "large-cap", "core", "broad", "u.s.", "us equity"}) {
            if (nm.find(k) != std::string::npos) return AssetClass::BroadEtf;
        }
        return AssetClass::SectorEtf;
    }
    return AssetClass::Equity;
}

// ---------------------------------------------------------------------------
//  asset-class criteria. Same output shape as the Buffett test, so the report and the
//  verdict logic are shared and a reader learns one layout.
// ---------------------------------------------------------------------------

static BuffettResult asset_test(AssetClass k, const Quote& q, const Fundamentals& f,
                                double treasury_10y, double inflation_assumed) {
    BuffettResult r;
    auto add = [&r](const std::string& n, const std::string& d, const std::string& b,
                    bool tested, bool pass, double val = 0, double thr = 0) {
        Criterion c;
        c.name = n; c.detail = d; c.basis = b;
        c.tested = tested; c.passed = pass; c.value = val; c.threshold = thr;
        r.criteria.push_back(c);
        if (!tested) ++r.untested;
        else if (pass) ++r.passed;
        else { ++r.failed; r.reasons.push_back(n + ": " + d); }
    };

    switch (k) {
        // ================================================================
        case AssetClass::BroadEtf: {
            // For a wide index fund the only thing you control is cost. Buffett's own
            // instruction for most people is a low-cost index fund, so "cheap" here means
            // cheap to OWN, not trading below some computed value.
            if (f.expense_ratio > 0) {
                bool p = f.expense_ratio <= 0.20;
                char b0[64];
                std::snprintf(b0, sizeof b0, "%.3f%% expense ratio (needs <= 0.20%%)", f.expense_ratio);
                add("Cost of ownership", b0,
                    "On a broad index fund the expense ratio is the one reliable predictor of "
                    "your return relative to the index. Every 1% a year compounds away from you",
                    true, p, f.expense_ratio, 0.20);
                if (p) r.strengths.push_back("Costs only " + pct(f.expense_ratio, 3) + " a year");
            } else {
                add("Cost of ownership", "expense ratio not reported",
                    "the single most important number for an index fund, and it is missing",
                    false, false);
            }
            if (f.market_cap > 0) {
                bool p = f.market_cap >= 1e9;
                add("Fund size", fmt_money(f.market_cap) + " in assets (needs >= $1B)",
                    "A fund under about $1B risks being closed or merged, which can force a "
                    "taxable sale at a moment you did not choose", true, p, f.market_cap, 1e9);
            }
            if (f.dividend_yield > 0) {
                bool p = f.dividend_yield >= 0.5;
                add("Distribution", pct(f.dividend_yield, 2) + " yield",
                    "Not a quality test - broad funds distribute whatever their holdings pay. "
                    "Informational so you can compare like with like", true, p, f.dividend_yield, 0.5);
            }
            add("Not leveraged", "assumed standard (1x)",
                "A 2x or 3x fund is not an index fund; it is a short-term trading instrument "
                "whose daily reset guarantees it diverges from the index over time", false, false);
            r.verdict = (r.failed == 0 && r.passed >= 1) ? "BUY AND HOLD" : "PASS";
            break;
        }

        // ================================================================
        case AssetClass::SectorEtf: {
            if (f.expense_ratio > 0) {
                bool p = f.expense_ratio <= 0.50;
                char b0[64];
                std::snprintf(b0, sizeof b0, "%.3f%% expense ratio (needs <= 0.50%%)", f.expense_ratio);
                add("Cost of ownership", b0,
                    "Sector funds cost more than broad ones; past about 0.50% the fee is "
                    "eating a meaningful share of a normal year", true, p, f.expense_ratio, 0.50);
            } else {
                add("Cost of ownership", "expense ratio not reported",
                    "cannot judge the fund without it", false, false);
            }
            if (f.have_pe) {
                bool p = f.pe < 25.0;
                add("Aggregate valuation", std::to_string(static_cast<int>(std::lround(f.pe))) +
                    "x earnings (needs < 25x)",
                    "A sector fund's P/E is a rough aggregate of its holdings - high means you "
                    "are paying up for the theme, not buying it cheap", true, p, f.pe, 25.0);
            }
            r.warnings.push_back(
                "A sector fund is a concentrated bet, not diversification. The same cheapness "
                "tests apply, but a single theme can stay cheap for a decade.");
            r.verdict = (r.failed == 0) ? "BUY AND HOLD" : "PASS";
            break;
        }

        // ================================================================
        case AssetClass::Reit: {
            // REIT earnings are distorted by depreciation, so P/E is the wrong lens. The
            // industry uses FFO. Without FFO, a REIT on a low P/E can look cheap while
            // actually paying out more than it earns.
            if (f.dividend_yield > 0) {
                bool p = f.dividend_yield >= 3.0;
                add("Income", pct(f.dividend_yield, 2) + " yield (needs >= 3%)",
                    "You own a REIT for the rent. Below about 3% you are paying for growth "
                    "that a property portfolio rarely delivers", true, p, f.dividend_yield, 3.0);
                if (p) r.strengths.push_back("Pays " + pct(f.dividend_yield, 2));
            } else {
                add("Income", "no distribution reported",
                    "a REIT that pays nothing is not doing the job", false, false);
            }
            if (f.payout_ratio > 0) {
                bool p = f.payout_ratio <= 90.0;
                add("Payout covered", pct(f.payout_ratio, 0) + " of earnings (needs <= 90%)",
                    "REITs distribute most of their taxable income by law, so a high payout is "
                    "normal - but above 90% there is no cushion for a bad year", true, p,
                    f.payout_ratio, 90.0);
            }
            if (f.have_pe) {
                bool p = f.pe < 20.0;
                add("Price vs earnings", std::to_string(static_cast<int>(std::lround(f.pe))) +
                    "x (needs < 20x)",
                    "A rough proxy only. P/E understates a REIT's cash flow because "
                    "depreciation is a non-cash charge - use P/FFO from the supplement if you "
                    "have it", true, p, f.pe, 20.0);
            }
            if (f.have_debt) {
                bool p = f.debt_to_equity <= 150.0;
                add("Leverage", pct(f.debt_to_equity, 0) + " debt/equity (needs <= 150%)",
                    "Property is normally bought with debt, so some is expected. Above 150% a "
                    "rise in rates turns a sound portfolio into a distressed one", true, p,
                    f.debt_to_equity, 150.0);
            }
            r.warnings.push_back(
                "P/FFO is the correct REIT metric and it is not in this feed. Treat the P/E "
                "line as indicative only.");
            r.verdict = (r.failed == 0) ? "BUY AND HOLD" : "PASS";
            break;
        }

        // ================================================================
        case AssetClass::BondFund: {
            // For fixed income "undervalued" is not a valuation question at all - it is
            // whether the yield beats inflation after costs. That is the whole test.
            if (f.dividend_yield > 0) {
                double real = f.dividend_yield - inflation_assumed;
                char b0[128];
                std::snprintf(b0, sizeof b0, "%.2f%% yield less %.1f%% inflation = %+.2f%% real",
                              f.dividend_yield, inflation_assumed, real);
                bool p = real > 0;
                add("Real yield", b0,
                    "A bond paying less than inflation loses purchasing power with perfect "
                    "certainty. This is the only test that matters for fixed income", true, p,
                    real, 0.0);
                if (p) r.strengths.push_back("Beats inflation by " + pct(real, 2));
                else r.reasons.push_back("Yields less than inflation - guaranteed real loss");
            } else {
                add("Real yield", "no yield reported",
                    "cannot assess fixed income without a yield", false, false);
            }
            if (f.expense_ratio > 0) {
                bool p = f.expense_ratio <= 0.30;
                char b0[64];
                std::snprintf(b0, sizeof b0, "%.3f%% expense (needs <= 0.30%%)", f.expense_ratio);
                add("Cost of ownership", b0,
                    "On a 4% yield a 0.75% fee takes almost a fifth of your income", true, p,
                    f.expense_ratio, 0.30);
            }
            if (f.beta > 0) {
                add("Rate sensitivity", "beta " + std::to_string(f.beta).substr(0, 4),
                    "Long-duration funds fall hard when rates rise. Not pass/fail - it is a "
                    "risk you are choosing", false, false);
            }
            r.warnings.push_back(
                "Duration is the number that decides what happens to this fund when rates "
                "move, and it is not in this feed. Long-dated funds are not 'safe' - TLT fell "
                "over 50% from its high.");
            r.verdict = (r.failed == 0 && r.passed >= 1) ? "BUY AND HOLD" : "PASS";
            break;
        }

        // ================================================================
        case AssetClass::Commodity: {
            // No earnings, no cash flow, no intrinsic value in the Buffett sense. Anything
            // that claims to compute a margin of safety here is making it up.
            if (q.week52_high > 0 && q.week52_low > 0 && q.price > 0) {
                double range = q.week52_high - q.week52_low;
                double pos = range > 0 ? (q.price - q.week52_low) / range * 100.0 : 50.0;
                char b0[96];
                std::snprintf(b0, sizeof b0, "%.0f%% of the way up its 52-week range", pos);
                bool p = pos < 50.0;
                add("Position in range", b0,
                    "A commodity has no earnings to value it against, so the only honest "
                    "measure is where it sits relative to its own recent range. Below the "
                    "midpoint is the cheaper half", true, p, pos, 50.0);
            }
            add("Intrinsic value", "not computable",
                "Buffett's method needs owner earnings. Gold produces no cash flow, so there "
                "is NO margin of safety to calculate - anyone who gives you one has invented "
                "it", false, false);
            r.warnings.push_back(
                "This tool CANNOT value a commodity. It has no earnings, no cash flow and no "
                "moat. What it can tell you is where the price sits in its own range. Buffett "
                "has been openly sceptical of gold for exactly this reason: it produces "
                "nothing, so it is a bet on what someone else will pay.");
            r.verdict = r.failed == 0 ? "BUY AND HOLD" : "PASS";
            r.verdict = "PASS";   // never a buy on this framework
            r.warnings.push_back(
                "Forced to PASS: this framework cannot justify buying something it cannot "
                "value. That is a limitation of the method, not a verdict on the asset.");
            break;
        }

        // ================================================================
        case AssetClass::Crypto: {
            r.warnings.push_back(
                "Out of scope. This tool applies Buffett's owner-earnings method, which needs "
                "a business that produces cash. A cryptocurrency produces none, so no "
                "intrinsic value can be computed and no margin of safety exists. Every "
                "number here would be fabricated, so none is given.");
            add("Intrinsic value", "not applicable to this method",
                "no cash flow, therefore no owner earnings, therefore no valuation",
                false, false);
            r.verdict = "PASS";
            break;
        }

        // ================================================================
        default:
            return buffett_test(q, f, treasury_10y, 0, false);
    }

    int tested = r.passed + r.failed;
    r.score = tested > 0 ? (100.0 * r.passed / tested) : 0.0;

    // MINIMUM EVIDENCE GATE - applied here so it covers EVERY asset class.
    // The stock path applies it inside buffett_test(); the fund, bond, REIT and commodity
    // branches build their result directly and would otherwise slip past it. VTI proved
    // the hole: "1 passed / 0 failed - 100/100 - BUY AND HOLD" on a single expense-ratio
    // test. Only fires when the result is still a BUY, so stocks gated upstream are not
    // double-warned.
    const int kMinCriteria = 4;
    if (tested < kMinCriteria && r.verdict == "BUY AND HOLD") {
        r.verdict = "PASS";
        char w[256];
        std::snprintf(w, sizeof w,
                      "Only %d criterion could be evaluated (need %d). There is not enough "
                      "data here for a recommendation either way - this is an abstention, "
                      "not a rejection.", tested, kMinCriteria);
        r.warnings.push_back(w);
    }
    return r;
}

// ============================================================================
//  REPORTING
// ============================================================================

static void hr(char c = '=', int n = 78) {
    std::cout << col(C::Grey) << std::string(n, c) << col(C::Reset) << "\n";
}

static void rule(const std::string& title) {
    std::cout << "\n" << col(C::Bold) << col(C::Cyan) << title << col(C::Reset) << "\n";
    std::cout << col(C::Grey) << std::string(std::min<size_t>(title.size(), 78), '-')
              << col(C::Reset) << "\n";
}

static std::string verdict_colour(const std::string& v) {
    if (v == "BUY AND HOLD") return col(C::Green) + col(C::Bold) + v + col(C::Reset);
    return col(C::Red) + col(C::Bold) + v + col(C::Reset);
}

// ============================================================================
//  CHARTS
//  A terminal line chart has to work in a fixed-width cell grid with no partial
//  block heights available everywhere, so the value axis is quantised to whole
//  rows and each column carries the single point for its year. Labelled on the
//  left with real dollar amounts, because an unlabelled line is decoration.
// ============================================================================

// Draw growth of `start` compounding at `rate_pct` for `years`, as a line chart
// plus a year-by-year bar listing. Returns nothing; prints.
static void draw_growth_chart(double start, double rate_pct, int years,
                              const std::string& label, double inflation = 0.0) {
    if (years <= 0 || years > 60 || start <= 0) return;

    const int H = 14;          // plot height in rows
    const int W = 52;          // plot width in columns

    // series: value at the end of each year, plus year 0 (the starting stake)
    std::vector<double> real(years + 1), nom(years + 1);
    nom[0] = real[0] = start;
    double r = rate_pct / 100.0;
    for (int y = 1; y <= years; ++y)
        nom[y] = nom[y - 1] * (1.0 + r);

    // inflation-adjusted series for the honest comparison
    double inf = inflation / 100.0;
    for (int y = 0; y <= years; ++y)
        real[y] = nom[y] / std::pow(1.0 + inf, y);

    double lo = start, hi = start;
    for (int y = 0; y <= years; ++y) { lo = std::min(lo, real[y]); hi = std::max(hi, nom[y]); }
    if (hi <= lo) hi = lo + 1.0;

    std::cout << "\n  " << col(C::Bold) << "GROWTH CHART" << col(C::Reset)
              << col(C::Grey) << "   " << label << col(C::Reset) << "\n";
    std::cout << col(C::Grey) << "  " << std::string(74, '-') << col(C::Reset) << "\n";

    // map a value to a row index (0 = bottom)
    auto row_of = [&](double v) {
        int k = static_cast<int>(std::lround((v - lo) / (hi - lo) * (H - 1)));
        return std::max(0, std::min(H - 1, k));
    };

    // column for a year (0..W-1)
    auto col_of = [&](int y) {
        if (years == 0) return 0;
        return static_cast<int>(std::lround(static_cast<double>(y) / years * (W - 1)));
    };

    std::vector<std::vector<char>> grid(H, std::vector<char>(W, ' '));

    // Draw as a FILLED AREA, not a scatter of points. A line chart in a fixed cell grid
    // renders as broken dots and stray marks; filling from the baseline up to the value
    // reads unambiguously at any terminal size and cannot be mistaken for noise.
    //   '#' = nominal value
    //   '=' = inflation-adjusted value, drawn as the top edge inside the fill
    for (int c = 0; c < W; ++c) {
        // which year does this column belong to
        int y = (years == 0) ? 0
              : static_cast<int>(std::lround(static_cast<double>(c) / (W - 1) * years));
        y = std::max(0, std::min(years, y));
        int rn = row_of(nom[y]);
        int rr = row_of(real[y]);
        for (int r = 0; r <= rn; ++r) grid[r][c] = '#';
        if (rr >= 0 && rr <= rn) grid[rr][c] = '=';
    }

    // render top-down with a cash-labelled y-axis
    for (int r = H - 1; r >= 0; --r) {
        double v = lo + (hi - lo) * (static_cast<double>(r) / (H - 1));
        std::cout << "  " << col(C::Grey) << std::setw(10) << fmt_money(v) << " "
                  << col(C::Reset) << col(C::Green) << "|" << col(C::Reset);
        for (int c = 0; c < W; ++c) {
            char ch = grid[r][c];
            if (ch == '#') std::cout << col(C::Green) << "#" << col(C::Reset);
            else if (ch == '=') std::cout << col(C::Cyan) << "=" << col(C::Reset);
            else std::cout << ' ';
        }
        std::cout << "\n";
    }
    // baseline + x-axis
    std::cout << "  " << col(C::Grey) << std::string(10, ' ') << " +"
              << std::string(W, '-') << col(C::Reset) << "\n";

    // x labels: now, midpoint, horizon - positioned by column so they sit under the data
    {
        std::string axis(W + 1, ' ');
        auto put = [&](int colpos, const std::string& txt) {
            if (colpos < 0) colpos = 0;
            if (colpos + static_cast<int>(txt.size()) > static_cast<int>(axis.size()))
                colpos = static_cast<int>(axis.size()) - static_cast<int>(txt.size());
            for (size_t k = 0; k < txt.size(); ++k)
                axis[colpos + k] = txt[k];
        };
        put(0, "now");
        if (years >= 4) put(static_cast<int>(std::lround(W * 0.5)) - 1, std::to_string(years / 2) + "y");
        put(W - static_cast<int>(std::to_string(years).size()) - 1, std::to_string(years) + "y");
        std::cout << "  " << col(C::Grey) << std::string(11, ' ') << axis
                  << col(C::Reset) << "\n";
    }

    std::cout << "  " << col(C::Grey) << std::string(11, ' ') << "y = years from now"
              << col(C::Reset) << "\n";
    std::cout << "  " << col(C::Green) << "  ##" << col(C::Reset) << col(C::Grey)
              << " nominal" << col(C::Reset) << "   " << col(C::Cyan) << "==" << col(C::Reset)
              << col(C::Grey) << " inflation-adjusted" << col(C::Reset) << "\n";

    // ---- year-by-year table, because a chart shows shape and a table shows numbers ----
    if (years <= 30) {
        std::cout << "\n  " << col(C::Grey)
                  << "  year      nominal        real (today's $)   bar" << col(C::Reset) << "\n";
        double peak = nom[years];
        for (int y = 0; y <= years; ++y) {
            int bars = static_cast<int>(std::lround(nom[y] / peak * 30.0));
            std::cout << "  " << std::setw(5) << y << std::setw(14) << fmt_money(nom[y])
                      << std::setw(18) << fmt_money(real[y]) << "   "
                      << col(C::Green) << std::string(std::max(0, bars), '#') << col(C::Reset)
                      << "\n";
        }
    }
}

// full report for one symbol
static void report(const std::string& sym, const Quote& q, const Fundamentals& f,
                   const BuffettResult& b, const Growth& g,
                   const CNBC::Row* cnbc, const Fox::Row* fox, double treasury) {
    hr();
    std::cout << col(C::Bold) << sym << col(C::Reset);
    if (!f.name.empty()) std::cout << "  " << f.name;
    std::cout << "\n";
    // the class decides which criteria were applied, so it must be visible
    {
        AssetClass k = classify(sym, q.instrument_type, f.sector, f.name);
        std::cout << col(C::Cyan) << "  " << class_name(k) << col(C::Reset);
        if (!f.sector.empty()) std::cout << col(C::Grey) << "  " << f.sector
                                        << (f.industry.empty() ? "" : " / " + f.industry)
                                        << col(C::Reset);
        std::cout << "\n";
    }
    hr();

    // ---- price ----
    std::cout << "  " << col(C::Bold) << "Price" << col(C::Reset) << "  $"
              << std::fixed << std::setprecision(2) << q.price;
    if (q.change_pct != 0) {
        std::cout << "  " << (q.change >= 0 ? col(C::Green) : col(C::Red))
                  << (q.change >= 0 ? "+" : "") << q.change << " ("
                  << pct(q.change_pct, 2) << ")" << col(C::Reset);
    }
    std::cout << "\n        52w range $" << q.week52_low << " - $" << q.week52_high;
    if (q.week52_high > 0) {
        double off = (q.price / q.week52_high - 1.0) * 100.0;
        std::cout << "  (" << pct(off, 0) << " from high)";
    }
    std::cout << "\n        mkt cap " << fmt_money(f.market_cap);
    if (f.have_pe) std::cout << "   P/E " << std::setprecision(1) << f.pe << "x";
    if (f.have_pb) std::cout << "   P/B " << f.pb << "x";
    std::cout << "\n";

    // ---- source agreement ----
    std::cout << "\n  " << col(C::Bold) << "Sources" << col(C::Reset) << "\n";
    std::cout << "    Yahoo        $" << std::setprecision(2) << q.price
              << "  P/E " << (f.have_pe ? std::to_string(static_cast<int>(std::lround(f.pe))) + "x" : "n/a")
              << "\n";
    if (cnbc && cnbc->ok) {
        double diff = q.price > 0 ? (cnbc->last / q.price - 1.0) * 100.0 : 0;
        std::cout << "    CNBC         $" << cnbc->last << "  P/E "
                  << (cnbc->pe > 0 ? std::to_string(static_cast<int>(std::lround(cnbc->pe))) + "x" : "n/a")
                  << col(C::Grey) << "   (" << pct(diff, 3) << " vs Yahoo)" << col(C::Reset) << "\n";
        if (std::fabs(diff) > 1.0) {
            std::cout << "    " << col(C::Yellow)
                      << "warning: the two sources disagree by more than 1%. One is stale or "
                         "one is wrong - check before acting." << col(C::Reset) << "\n";
        }
        if (cnbc->pe > 0 && f.have_pe && std::fabs(cnbc->pe - f.pe) / std::max(1.0, f.pe) > 0.10) {
            std::cout << "    " << col(C::Yellow)
                      << "warning: P/E disagrees by >10% between sources ("
                      << f.pe << "x vs " << cnbc->pe << "x)." << col(C::Reset) << "\n";
        }
    } else {
        std::cout << "    CNBC         unavailable\n";
    }
    if (fox && fox->reachable) {
        std::cout << "    Fox Business " << (fox->identity_confirmed ? "identity confirmed" : "reachable")
                  << ", day change " << (fox->have_change
                        ? (fox->title_change >= 0 ? "+" : "") + std::to_string(fox->title_change)
                        : "n/a")
                  << col(C::Grey) << "  (no price API exists; corroboration only)"
                  << col(C::Reset) << "\n";
        if (fox->have_change && q.change != 0 &&
            std::fabs(fox->title_change - q.change) > std::max(0.05, std::fabs(q.change) * 0.5)) {
            std::cout << "    " << col(C::Yellow)
                      << "note: Fox's change figure differs from Yahoo's by more than half; "
                         "it may be from a different session." << col(C::Reset) << "\n";
        }
    } else if (fox) {
        std::cout << "    Fox Business unreachable\n";
    }

    // ---- criteria ----
    // The score carries its denominator, because "100/100" from two tests and "100/100" from
    // ten are not the same claim. Without this, a two-criterion bond fund outranks a fully
    // tested stock and the ranking silently compares unequal evidence.
    int tested_total = b.passed + b.failed;
    rule("BUFFETT TEST   " + std::to_string(b.passed) + " passed / " +
         std::to_string(b.failed) + " failed / " + std::to_string(b.untested) + " untested" +
         "   score " + std::to_string(static_cast<int>(std::lround(b.score))) + "/100" +
         "  (" + std::to_string(b.passed) + "/" + std::to_string(tested_total) + " tested)");
    for (const auto& c : b.criteria) {
        const char* mark = c.tested ? (c.passed ? "PASS" : "FAIL") : "n/a ";
        std::string mcol = c.tested ? (c.passed ? col(C::Green) : col(C::Red)) : col(C::Grey);
        std::cout << "  " << mcol << "[" << mark << "]" << col(C::Reset) << " "
                  << std::left << std::setw(24) << c.name << col(C::Reset)
                  << c.detail << "\n";
        if (!c.tested || !c.passed) {
            std::cout << "         " << col(C::Grey) << c.basis << col(C::Reset) << "\n";
        }
    }

    // ---- value ----
    if (b.has_intrinsic) {
        rule("WHAT IT IS WORTH");
        std::cout << "  Owner earnings capitalised at the 10-year Treasury ("
                  << pct(treasury, 2) << "): $" << std::setprecision(2) << b.intrinsic
                  << " per share\n";
        std::cout << "  Price $" << q.price << " is "
                  << (b.margin_of_safety >= 0
                        ? col(C::Green) + pct(b.margin_of_safety, 1) + " BELOW" + col(C::Reset)
                        : col(C::Red) + pct(-b.margin_of_safety, 1) + " ABOVE" + col(C::Reset))
                  << " that value\n";
        if (b.margin_of_safety >= 25)
            std::cout << "  " << col(C::Green) << "Clears the 25% margin of safety Buffett "
                         "insists on." << col(C::Reset) << "\n";
        else
            std::cout << "  " << col(C::Red) << "Short of the 25% margin of safety. "
                         "Buffett's whole method is refusing to pay full price." << col(C::Reset) << "\n";
    }

    // ---- growth ----
    if (g.ok) {
        rule("GROWTH POTENTIAL");
        std::cout << "  Earnings growth    " << std::setprecision(1)
                  << (f.have_growth ? pct(g.earnings_growth) : "n/a");
        if (g.growth_clamped_from != 0) {
            std::cout << "  " << col(C::Yellow) << "(clamped to " << pct(g.growth_used, 1)
                      << " for the projection: " << pct(g.growth_clamped_from, 1)
                      << " is a low-base-year artefact, not a decade-long rate)"
                      << col(C::Reset);
        }
        std::cout << "\n";
        std::cout << "  Dividend yield     " << pct(g.dividend_yield, 2) << "\n";
        if (g.valuation_drag != 0)
            std::cout << "  Valuation drag     " << pct(g.valuation_drag, 2)
                      << "  " << col(C::Grey)
                      << "(the multiple contracting back toward a sustainable level)"
                      << col(C::Reset) << "\n";
        std::cout << "  Expected return    " << col(C::Bold) << pct(g.expected_return, 2)
                  << col(C::Reset) << " per year\n";
        std::cout << "  $1 becomes        $" << std::setprecision(2) << g.ten_year_multiple
                  << " in 10 years\n";
        if (g.years_to_double > 0)
            std::cout << "  Time to double     " << col(C::Bold) << std::setprecision(1)
                      << g.years_to_double << " years" << col(C::Reset) << "\n";
        if (b.has_intrinsic) {
            if (g.upside_pct > 0)
                std::cout << "  Upside to value    " << col(C::Green) << pct(g.upside_pct, 0)
                          << col(C::Reset) << ", plausibly reached in "
                          << std::setprecision(1) << g.years_to_intrinsic << " years\n";
            else
                std::cout << "  Upside to value    " << col(C::Red) << pct(g.upside_pct, 0)
                          << col(C::Reset) << " - priced above owner-earnings value already\n";
        }
    }

    // ---- verdict ----
    hr();
    std::cout << "\n  " << col(C::Bold) << "VERDICT:  " << verdict_colour(b.verdict)
              << col(C::Reset) << "\n\n";
    if (!b.strengths.empty()) {
        std::cout << "  " << col(C::Green) << "In its favour" << col(C::Reset) << "\n";
        for (const auto& s : b.strengths) std::cout << "    + " << s << "\n";
    }
    if (!b.reasons.empty()) {
        std::cout << "  " << col(C::Red) << "Against it" << col(C::Reset) << "\n";
        for (const auto& s : b.reasons) std::cout << "    - " << s << "\n";
    }
    for (const auto& w : b.warnings) {
        std::cout << "  " << col(C::Yellow) << "! " << w << col(C::Reset) << "\n";
    }

    // always say what a screen cannot do
    std::cout << "\n  " << col(C::Grey)
              << "A screen cannot tell you whether the business is understandable, whether "
                 "the moat is durable, or whether management is honest. Those are the "
                 "questions Buffett actually spends his time on, and a PASS here is not a "
                 "verdict on the company - only on its numbers today."
              << col(C::Reset) << "\n";
    hr();
    std::cout << "\n";
}

// one-line summary for the scan table
static void summary_row(const std::string& sym, const Fundamentals& f, const BuffettResult& b,
                        const Growth& g) {
    // Build each cell as a real std::string. The previous version passed
    // (std::to_string(...) + "x").c_str() straight into snprintf - legal only because
    // temporaries live to the end of the full expression, and fragile to any refactor.
    auto num = [](double v, const char* suffix) {
        return std::to_string(static_cast<int>(std::lround(v))) + suffix;
    };

    int tested = b.passed + b.failed;
    // An abstention is not a score of 100. Showing "100" beside PASS for a fund we could
    // only test once made the ranking compare unequal evidence as if it were equal.
    std::string score = (tested < 4) ? "n/a" : std::to_string(static_cast<int>(std::lround(b.score)));

    std::string pe   = f.have_pe     ? num(f.pe, "x")            : "-";
    std::string roe  = f.have_roe    ? num(f.roe, "%")           : "-";
    std::string marg = f.have_margin ? num(f.net_margin, "%")    : "-";
    std::string fcf  = f.have_fcf    ? fmt_money(f.free_cashflow): "-";
    std::string er   = g.ok          ? pct(g.expected_return, 1) : "-";

    std::printf("  %-6s %8s %6s %7s %7s %8s %6s  ", sym.c_str(), pe.c_str(), roe.c_str(),
                marg.c_str(), fcf.c_str(), er.c_str(), score.c_str());

    if (b.verdict == "BUY AND HOLD")
        std::cout << col(C::Green) << "BUY AND HOLD" << col(C::Reset);
    else if (tested < 4)
        std::cout << col(C::Yellow) << "ABSTAIN" << col(C::Reset) << col(C::Grey)
                  << "  (only " << tested << " test" << (tested == 1 ? "" : "s") << ")"
                  << col(C::Reset);
    else
        std::cout << col(C::Red) << "PASS" << col(C::Reset);
    std::cout << "\n";
}

// ============================================================================
//  MAIN
// ============================================================================

// A deliberately mixed universe: index funds, bond funds, REITs, commodities and a couple of
// stocks. Each is tested with ITS OWN class criteria, so a bond fund is judged on real yield
// and a gold ETF is not pretend-valued on owner earnings.
static const std::vector<std::string>& asset_universe() {
    static const std::vector<std::string> u = {
        "VTI", "VOO", "VXUS", "AVUV", "VBR",                  // broad index
        "BND", "AGG", "SHY", "IEF", "TLT", "TIP", "LQD", "HYG", "BIL",  // fixed income
        "O", "VNQ", "SCHH", "PLD", "SPG",                     // REITs
        "GLD", "SLV", "IAU", "USO", "DBC",                    // commodities
        "SCHD", "VIG", "QQQ", "XLE", "XLF", "SMH",            // sector / thematic
        "KO", "JNJ", "BRK-B"                                  // equities
    };
    return u;
};

static double treasury_rate(Http& http) {
    // ^TNX value IS the 10-year yield in percent (4.96 = 4.96%)
    std::string body;
    if (!http.get("https://query1.finance.yahoo.com/v8/finance/chart/%5ETNX"
                  "?range=1d&interval=1d", body))
        return 4.5;
    json::V d = json::parse(body);
    double v = 0;
    if (d["chart"]["result"][0]["meta"]["regularMarketPrice"].num(v) && v > 1 && v < 20)
        return v;
    return 4.5;
}

static void usage() {
    std::cout <<
R"(cheapscan - find cheap stocks AND inexpensive assets, test each against a reconstructed
             Buffett standard, and say plainly whether to hold or pass

  cheapscan                 scan the default cheap-stock universe
  cheapscan SYM [SYM...]    analyse specific symbols in full
  cheapscan --search TEXT   search stocks, ETFs, index funds, bonds, REITs and commodities
  cheapscan --search TEXT --class stock|etf|index|bond|reit|commodity
                            the same search, filtered to one asset class
  cheapscan --assets        scan a mixed universe: index funds, bonds, REITs, commodities,
                            sector funds and stocks, each judged on its OWN class criteria
  cheapscan --chart         draw the growth chart for each symbol
  cheapscan --amount N      starting stake for the chart (default 10000)
  cheapscan --years N       chart horizon in years (default 10)
  cheapscan --scan ID       use a specific Yahoo universe (see --list)
  cheapscan --limit N       how many candidates to analyse per universe (default 12)
  cheapscan --max-price N   only consider candidates under this price
  cheapscan --inflation N   assumed inflation % for the real-yield test (default 3.0)
  cheapscan --csv FILE      write every analysed row to CSV
  cheapscan --list          list the available universes
  cheapscan --verbose       show each fetch

Every asset class gets its own criteria:
  Stock          ROE, debt vs earnings, margin, owner earnings, margin of safety, P/E
  Broad ETF      expense ratio, fund size, distribution - cost is the thing you control
  Sector ETF     expense ratio, aggregate valuation, concentration warning
  REIT           yield, payout cover, P/E (proxy), leverage - P/FFO is the correct metric
  Bond fund      REAL yield vs inflation, expense ratio, rate-sensitivity warning
  Commodity      position in its 52-week range only - no earnings, so NO intrinsic value
  Crypto         out of scope for this method, and says so rather than inventing a number

Verdicts are BUY AND HOLD or PASS, derived from named, printed criteria - never a
black box and never investment advice.
)";
}

int main(int argc, char** argv) {
    curl_global_init(CURL_GLOBAL_DEFAULT);
    Http http;
    Yahoo yahoo(http);
    CNBC cnbc(http);
    Fox fox(http);

    std::vector<std::string> symbols;
    std::string scan_id = "aggressive_small_caps";
    std::string csv_path;
    std::string search_q;
    std::string search_class;   // filter: stock / etf / index / bond / reit / commodity
    int limit = 12;
    double max_price = 0;
    bool verbose = false, list_only = false, assets_mode = false;
    double inflation = 3.0;
    bool show_chart = false;
    double chart_amount = 10000.0;
    int chart_years = 10;

    for (int i = 1; i < argc; ++i) {
        std::string a = argv[i];
        auto next = [&](const char* what) -> std::string {
            if (i + 1 >= argc) { std::cerr << "  " << what << " needs a value\n"; std::exit(2); }
            return argv[++i];
        };
        if (a == "--help" || a == "-h") { usage(); return 0; }
        else if (a == "--list") list_only = true;
        else if (a == "--verbose" || a == "-v") verbose = true;
        else if (a == "--assets") assets_mode = true;
        else if (a == "--search") search_q = next("--search");
        else if (a == "--class") search_class = next("--class");
        else if (a == "--chart") show_chart = true;
        else if (a == "--amount") chart_amount = std::atof(next("--amount").c_str());
        else if (a == "--years") chart_years = std::atoi(next("--years").c_str());
        else if (a == "--inflation") inflation = std::atof(next("--inflation").c_str());
        else if (a == "--scan") scan_id = next("--scan");
        else if (a == "--limit") limit = std::atoi(next("--limit").c_str());
        else if (a == "--max-price") max_price = std::atof(next("--max-price").c_str());
        else if (a == "--csv") csv_path = next("--csv");
        else if (!a.empty() && a[0] == '-') { std::cerr << "  unknown option " << a << "\n"; return 2; }
        else symbols.push_back(a);
    }

    // ---- search mode: look a name up instead of guessing a ticker ----
    if (!search_q.empty()) {
        auto hits = yahoo.search(search_q, 40);
        if (hits.empty()) {
            std::cout << "\n  nothing found for \"" << search_q << "\".\n\n";
            curl_global_cleanup();
            return 0;
        }
        // normalise the requested class filter
        auto want = [&](const Yahoo::Hit& h) -> bool {
            if (search_class.empty()) return true;
            std::string c = search_class;
            for (auto& ch : c) ch = static_cast<char>(std::tolower(ch));
            if (c == "stock" || c == "equity") return h.type == "EQUITY";
            if (c == "etf") return h.type == "ETF";
            if (c == "index" || c == "fund") return h.type == "INDEX" || h.type == "MUTUALFUND";
            if (c == "bond") {
                std::string n = h.name;
                for (auto& ch : n) ch = static_cast<char>(std::tolower(ch));
                return n.find("bond") != std::string::npos ||
                       n.find("treasur") != std::string::npos ||
                       n.find("aggregate") != std::string::npos ||
                       n.find("fixed income") != std::string::npos ||
                       n.find("tip") != std::string::npos;
            }
            if (c == "reit") {
                std::string n = h.name;
                for (auto& ch : n) ch = static_cast<char>(std::tolower(ch));
                return n.find("reit") != std::string::npos ||
                       n.find("realty") != std::string::npos ||
                       n.find("properties") != std::string::npos;
            }
            if (c == "commodity") {
                std::string n = h.name;
                for (auto& ch : n) ch = static_cast<char>(std::tolower(ch));
                return n.find("gold") != std::string::npos ||
                       n.find("silver") != std::string::npos ||
                       n.find("oil") != std::string::npos ||
                       n.find("commodity") != std::string::npos;
            }
            return true;
        };

        std::vector<Yahoo::Hit> keep;
        for (const auto& h : hits) if (want(h)) keep.push_back(h);

        std::cout << "\n  " << col(C::Bold) << "SEARCH" << col(C::Reset) << "  \""
                  << search_q << "\"";
        if (!search_class.empty()) std::cout << col(C::Grey) << "   class: "
                                             << search_class << col(C::Reset);
        std::cout << "   " << col(C::Grey) << keep.size() << " of " << hits.size()
                  << " hits shown" << col(C::Reset) << "\n";
        std::cout << col(C::Grey) << "  " << std::string(74, '-') << col(C::Reset) << "\n";
        std::cout << "  " << col(C::Grey) << std::left << std::setw(10) << "SYMBOL"
                  << std::setw(10) << "TYPE" << std::setw(20) << "EXCHANGE"
                  << "NAME" << col(C::Reset) << "\n";

        for (const auto& h : keep) {
            std::string tc = col(C::Grey);
            if (h.type == "EQUITY") tc = col(C::Cyan);
            else if (h.type == "ETF") tc = col(C::Green);
            else if (h.type == "MUTUALFUND" || h.type == "INDEX") tc = col(C::Yellow);
            std::cout << "  " << col(C::Bold) << std::left << std::setw(10) << h.symbol
                      << col(C::Reset) << tc << std::setw(10)
                      << (h.type.empty() ? "?" : h.type) << col(C::Reset)
                      << col(C::Grey) << std::setw(20) << h.exch << col(C::Reset)
                      << h.name << "\n";
        }
        if (keep.empty()) {
            // Report what WAS found instead of a dead end. Searching "vanguard" returns only
            // equity ETFs, so filtering to bonds yields nothing - the user needs to know the
            // query itself did not reach bonds, not that the filter is broken.
            std::map<std::string, int> seen;
            for (const auto& h : hits) seen[h.type.empty() ? "?" : h.type]++;
            std::string avail;
            for (const auto& kv : seen) {
                if (!avail.empty()) avail += ", ";
                avail += kv.first + " x" + std::to_string(kv.second);
            }
            std::cout << "  " << col(C::Yellow)
                      << "  no \"" << search_class << "\" results in those hits."
                      << col(C::Reset) << "\n";
            std::cout << "  " << col(C::Grey) << "  this search returned: " << avail
                      << col(C::Reset) << "\n";
            std::cout << "  " << col(C::Grey)
                      << "  try a more specific query, e.g. --search \""
                      << search_q << " " << search_class << "\"" << col(C::Reset) << "\n";
        }
        std::cout << "\n  " << col(C::Grey)
                  << "Run any symbol above directly:  cheapscan " << search_q
                  << "   or filter with --class stock|etf|index|bond|reit|commodity"
                  << col(C::Reset) << "\n\n";
        curl_global_cleanup();
        return 0;
    }

    if (list_only) {
        std::cout << "\n  Universes that work without authentication:\n\n";
        std::cout << "    aggressive_small_caps      small caps, many under $5\n";
        std::cout << "    most_shorted_stocks        heavily shorted, highest risk\n";
        std::cout << "    small_cap_gainers          movers, very speculative\n";
        std::cout << "    undervalued_growth_stocks  growth at a discount\n";
        std::cout << "    undervalued_large_caps     large caps at a discount\n";
        std::cout << "    most_actives               highest volume\n";
        std::cout << "    growth_technology_stocks   tech growth\n\n";
        std::cout << "  deep_value, week_52_low and week_52_high DO NOT EXIST (HTTP 404),\n";
        std::cout << "  and a custom screener POST returns 401. Don't waste a run on them.\n\n";
        return 0;
    }

    double treasury = treasury_rate(http);
    std::cout << "\n" << col(C::Bold) << "cheapscan" << col(C::Reset)
              << col(C::Grey) << "  10-year Treasury " << pct(treasury, 2)
              << " (owner-earnings discount rate)" << col(C::Reset) << "\n";

    // ---- build the worklist ----
    struct Item { std::string sym; };
    std::vector<std::string> work = symbols;

    if (work.empty() && assets_mode) {
        work = asset_universe();
        std::cout << col(C::Grey) << "  scanning " << work.size()
                  << " mixed assets across every class" << col(C::Reset) << "\n";
    }

    if (work.empty()) {
        std::cout << col(C::Grey) << "  screening " << scan_id << " ..." << col(C::Reset) << "\n";
        auto cands = yahoo.screen(scan_id, std::max(limit * 4, 60));
        if (cands.empty()) {
            std::cout << "  the screener returned nothing. Yahoo may have changed it; try "
                         "--list for other universes.\n";
            curl_global_cleanup();
            return 1;
        }
        // prefer genuinely cheap names: positive P/E, under the price cap, and with the
        // data we need to test them at all
        std::vector<Yahoo::Candidate> usable;
        for (const auto& c : cands) {
            if (c.price <= 0) continue;
            if (max_price > 0 && c.price > max_price) continue;
            usable.push_back(c);
        }
        std::sort(usable.begin(), usable.end(), [](const Yahoo::Candidate& a,
                                                   const Yahoo::Candidate& b) {
            // cheaper P/E first, then smaller market cap
            double pa = a.pe > 0 ? a.pe : 1e9;
            double pb = b.pe > 0 ? b.pe : 1e9;
            if (std::fabs(pa - pb) > 0.01) return pa < pb;
            return a.market_cap < b.market_cap;
        });
        std::cout << col(C::Grey) << "  " << cands.size() << " returned, " << usable.size()
                  << " usable, taking " << std::min<size_t>(limit, usable.size())
                  << col(C::Reset) << "\n";
        for (size_t i = 0; i < usable.size() && static_cast<int>(i) < limit; ++i)
            work.push_back(usable[i].symbol);
    }

    if (work.empty()) { usage(); curl_global_cleanup(); return 1; }

    // ---- analyse ----
    std::vector<std::pair<std::string, BuffettResult>> buys;
    std::vector<std::pair<std::string, BuffettResult>> passes;
    std::ofstream csv;
    if (!csv_path.empty()) {
        csv.open(csv_path);
        csv << "symbol,name,sector,price,pe,forward_pe,pb,market_cap,roe_pct,net_margin_pct,"
               "debt_to_equity,fcf,div_yield,beta,intrinsic,margin_of_safety_pct,"
               "expected_return_pct,years_to_double,criteria_passed,criteria_failed,"
               "criteria_untested,score,verdict\n";
    }

    for (size_t idx = 0; idx < work.size(); ++idx) {
        const std::string& sym = work[idx];
        if (verbose) std::cout << col(C::Grey) << "  [" << (idx + 1) << "/" << work.size()
                               << "] " << sym << col(C::Reset) << "\n";

        auto q = yahoo.quote(sym);
        if (!q) {
            std::cout << "  " << col(C::Yellow) << sym << ": no quote (delisted, wrong "
                         "symbol, or rate-limited)" << col(C::Reset) << "\n";
            continue;
        }
        auto f = yahoo.fundamentals(sym);
        if (!f) {
            std::cout << "  " << col(C::Yellow) << sym << ": no fundamentals (crumb may have "
                         "expired; the quote still works)" << col(C::Reset) << "\n";
            continue;
        }

        // second and third sources
        CNBC::Row c_row;
        bool have_c = false;
        {
            auto c = cnbc.rest(sym);
            if (c) { c_row = *c; have_c = true; }
        }
        Fox::Row f_row = fox.check(sym);

        // Classify from the FEED, never assume. Applying stock criteria to a bond fund
        // produces a confident verdict that means nothing.
        AssetClass klass = classify(sym, q->instrument_type, f->sector, f->name);
        BuffettResult b = asset_test(klass, *q, *f, treasury, inflation);
        if (klass == AssetClass::Commodity || klass == AssetClass::Crypto ||
            klass == AssetClass::BondFund) {
            b.warnings.push_back(
                "Growth projection is not meaningful for a " + class_name(klass) +
                "; shown for completeness only.");
        }
        Growth g = growth_potential(*q, *f, b, 10);

        report(sym, *q, *f, b, g, have_c ? &c_row : nullptr, &f_row, treasury);

        // ---- growth chart ----
        // Only draw when the projection is meaningful. An unlabelled line for a commodity
        // or a bond fund would imply a growth rate the model does not actually have.
        if (show_chart) {
            if (g.ok && std::isfinite(g.expected_return)) {
                char lbl[160];
                std::snprintf(lbl, sizeof lbl, "%s at %.1f%%/yr for %d years",
                              fmt_money(chart_amount).c_str(), g.expected_return, chart_years);
                draw_growth_chart(chart_amount, g.expected_return, chart_years, lbl, inflation);
            } else {
                std::cout << "\n  " << col(C::Yellow)
                          << "no growth chart: this asset has no earnings growth rate to "
                             "project, so a line would be invented rather than computed"
                          << col(C::Reset) << "\n";
            }
        }

        if (b.verdict == "BUY AND HOLD") buys.push_back({sym, b});
        else passes.push_back({sym, b});

        if (csv.is_open()) {
            csv << sym << ",\"" << f->name << "\",\"" << f->sector << "\","
                << q->price << "," << (f->have_pe ? f->pe : 0) << ","
                << f->forward_pe << "," << (f->have_pb ? f->pb : 0) << ","
                << f->market_cap << "," << (f->have_roe ? f->roe : 0) << ","
                << (f->have_margin ? f->net_margin : 0) << ","
                << f->debt_to_equity << "," << (f->have_fcf ? f->free_cashflow : 0) << ","
                << f->dividend_yield << "," << f->beta << ","
                << b.intrinsic << "," << b.margin_of_safety << ","
                << g.expected_return << "," << g.years_to_double << ","
                << b.passed << "," << b.failed << "," << b.untested << ","
                << static_cast<int>(std::lround(b.score)) << ","
                << b.verdict << "\n";
            csv.flush();
        }

        // be polite to the endpoints - the quote APIs rate-limit
        std::this_thread::sleep_for(std::chrono::milliseconds(220));
    }

    // ---- summary ----
    rule("SUMMARY");
    std::cout << "  " << col(C::Bold)
              << "SYM       P/E    ROE   MARGIN     FCF   EXP.RET  SCORE  VERDICT"
              << col(C::Reset) << "\n";
    std::cout << col(C::Grey) << "  " << std::string(74, '-') << col(C::Reset) << "\n";

    for (const auto& p : buys) {
        auto f = yahoo.fundamentals(p.first);
        auto q = yahoo.quote(p.first);
        if (!f || !q) continue;
        Growth g = growth_potential(*q, *f, p.second, 10);
        summary_row(p.first, *f, p.second, g);
    }
    for (const auto& p : passes) {
        auto f = yahoo.fundamentals(p.first);
        auto q = yahoo.quote(p.first);
        if (!f || !q) continue;
        Growth g = growth_potential(*q, *f, p.second, 10);
        summary_row(p.first, *f, p.second, g);
    }

    std::cout << "\n  " << col(C::Green) << buys.size() << " buy and hold" << col(C::Reset)
              << "  /  " << col(C::Red) << passes.size() << " pass" << col(C::Reset) << "\n";
    if (!csv_path.empty())
        std::cout << "  CSV written to " << csv_path << "\n";
    std::cout << "\n  " << col(C::Grey)
              << "Not investment advice. A screen reads numbers; Buffett reads businesses."
              << col(C::Reset) << "\n\n";

    curl_global_cleanup();
    return 0;
}
