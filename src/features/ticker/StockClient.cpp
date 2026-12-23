#include "StockClient.h"
#include "Platform.h"
#include "CrashTrace.h"
#include <ArduinoJson.h>
#include <math.h>
#include <time.h>
#include <memory>
#include <new>

// Stack diet (v2.9.36). The ESP8266 runs loop() on a fixed 4 KB stack, and
// /api/status "stk" showed the ticker's fetch path leaving only ~256 bytes of
// it free -- with an interrupt's frame (a few hundred bytes, pushed onto
// whatever stack is running) able to land on top at any moment, that is close
// enough to overflow to explain crashes like the ones seen in September 2026.
// The ELF showed fetchUrl() with a 976-byte frame: GCC had inlined all seven
// parse*() functions into it, each with its own pair of JsonDocuments and
// locals, and gave every one of them separate stack slots at once. Keeping
// the parsers out of line means only the parser actually running holds stack,
// on top of a much smaller fetchUrl(); and the HTTPClient (~150 bytes) now
// lives on the heap for the duration of one request instead of the stack.
// v2.9.37 went one step further after the next ELF showed parseYahoo() itself
// at 640 bytes (parseCashQuote 608, parseCashChart 800): ArduinoJson's chained
// filter["a"]["b"][0]... proxies nest by value and GCC kept them all in the
// frame the recursive parse then sits on. Building the filter and reading the
// result now happen in their own out-of-line helpers, before and after the
// parse, so none of that is on the stack while it recurses.
#define STACK_LEAN __attribute__((noinline))

// See fetchUrl(): below this much free heap, skip building a JSON document.
static const uint32_t PARSE_MIN_FREE_HEAP = 6000;

// ---------------------------------------------------------------------------
// US market hours (for SymbolCfg.altSymbol — see config.h's BINANCE_HOST
// comment). Computed straight from UTC + a hand-rolled US DST rule, entirely
// independent of the device's own display timezone: NYSE/Nasdaq regular
// session is 9:30-16:00 America/New_York, Mon-Fri, DST 2nd-Sunday-March to
// 1st-Sunday-November. Doesn't know about market holidays — on a holiday this
// says "open" when it isn't, so a symbol with altSymbol set would show its
// Yahoo price frozen at the prior close instead of switching to Binance. A
// known, acceptable gap: holidays are a handful of days a year, and the
// symptom (a frozen-looking price) is the same one this feature exists to
// reduce, not a new failure mode.
static int8_t nthSundayOfMonth(int year, int month /*1-12*/, int n) {
  // Sakamoto's day-of-week algorithm — plain integer math, no struct tm and
  // no mktime(). mktime() normalizes a full tm struct and is surprisingly
  // stack-heavy on this platform's libc; calling it every stepSymbol tick ate
  // into the ESP8266's already-thin continuation stack enough to crash-loop
  // the device. This does the same job (day-of-week of the 1st of the month)
  // with a handful of local ints.
  static const int t[] = {0, 3, 2, 5, 0, 3, 5, 1, 4, 6, 2, 4};
  int y = (month < 3) ? year - 1 : year;
  int dow1 = (y + y / 4 - y / 100 + y / 400 + t[month - 1] + 1) % 7;   // 0 = Sunday, day = 1
  int firstSunday = 1 + ((7 - dow1) % 7);
  return firstSunday + 7 * (n - 1);
}

static bool usEasternIsDST(const struct tm& utc) {
  int y = utc.tm_year + 1900;
  int marchSun2 = nthSundayOfMonth(y, 3, 2);
  int novSun1   = nthSundayOfMonth(y, 11, 1);
  // Transitions are 2am ET (07:00 UTC in EST, 06:00 UTC in EDT) — a day-level
  // compare is precise enough here; the 1h edge case only matters in the hour
  // of the transition itself.
  if (utc.tm_mon + 1 < 3 || utc.tm_mon + 1 > 11) return false;
  if (utc.tm_mon + 1 > 3 && utc.tm_mon + 1 < 11) return true;
  if (utc.tm_mon + 1 == 3)  return utc.tm_mday >= marchSun2;
  /* November */            return utc.tm_mday < novSun1;
}

static bool usMarketRegularHoursNow() {
  time_t now = time(nullptr);
  if (now < 1700000000) return true;   // clock not synced yet — assume open, so a symbol just falls back to its normal Yahoo path instead of guessing wrong
  struct tm utc;
  gmtime_r(&now, &utc);
  int offsetHours = usEasternIsDST(utc) ? -4 : -5;

  time_t etNow = now + (time_t)offsetHours * 3600;
  struct tm et;
  gmtime_r(&etNow, &et);   // "UTC" broken-down fields of a shifted epoch = ET wall-clock fields

  if (et.tm_wday == 0 || et.tm_wday == 6) return false;   // weekend
  int minutesIntoDay = et.tm_hour * 60 + et.tm_min;
  return minutesIntoDay >= (9 * 60 + 30) && minutesIntoDay < (16 * 60);
}


static StockData g_stocks[MAX_SYMBOLS];
static uint8_t   g_count = 0;

static bool     g_refreshing = false;
static uint8_t  g_fetchIdx = 0;
// A symbol may need several requests (Yahoo mirror retry; cash.ch quote, its
// retry, then the chart). Each is a separate step so only ONE TLS handshake
// runs per service() call: a full-BearSSL ECDHE handshake takes ~1 s on the
// ESP8266, and chaining two or three in one loop() iteration starved the web
// server and tripped the watchdog. g_fetchPhase tracks the step for g_fetchIdx.
static uint8_t  g_fetchPhase = 0;

// ---------------------------------------------------------------------------
void stocksInit(const Settings& s) {
  // Hidden symbols (SymbolCfg.hidden) are skipped here entirely — never added
  // to g_stocks — rather than added-but-flagged: that's what makes them cost
  // nothing (no fetch, no display page, no portfolio-total contribution)
  // instead of just being invisible while still polling in the background.
  // Their settings (symbol/name/qty/cost/altSymbol) stay untouched in
  // Settings.ticker.symbols[], so re-enabling picks up right where it left off.
  g_count = 0;
  for (uint8_t i = 0; i < s.ticker.symbolCount; i++) {
    if (s.ticker.symbols[i].hidden) continue;
    StockData& d = g_stocks[g_count++];
    d.clear();
    strlcpy(d.symbol, s.ticker.symbols[i].symbol, MAX_SYMBOL_LEN);
    d.source = s.ticker.symbols[i].source;
    d.qty  = s.ticker.symbols[i].qty;
    d.cost = s.ticker.symbols[i].cost;
    strlcpy(d.altSymbol, s.ticker.symbols[i].altSymbol, MAX_SYMBOL_LEN);
    d.pctUnit = s.ticker.symbols[i].pctUnit;
    d.userNamed = (s.ticker.symbols[i].name[0] != 0);
    strlcpy(d.name,
            d.userNamed ? s.ticker.symbols[i].name : s.ticker.symbols[i].symbol,
            MAX_NAME_LEN);
    d.nextTryMs = millis();     // every symbol is due right away
  }
  // g_fetchIdx/g_fetchPhase must be reset here too: stocksInit() re-runs
  // whenever settings are saved (TickerMode's begin()/invalidate()), not just
  // at boot. If the symbol list just got SHORTER (e.g. a ticker deleted or
  // hidden) and g_fetchIdx was left pointing past the new g_count,
  // stocksService()'s "while (g_fetchIdx < g_count) ..." loop falls through
  // immediately on every future call — g_fetchIdx never gets a chance to wrap
  // back to 0, so every symbol silently stops updating forever (visible as a
  // screen frozen on stale data, web UI still responsive) until the device
  // is rebooted.
  g_fetchIdx = 0;
  g_fetchPhase = 0;
  g_refreshing = false;
}

void stocksForceRefresh() {
  uint32_t now = millis();
  for (uint8_t i = 0; i < g_count; i++) {
    g_stocks[i].nextTryMs = now;
    g_stocks[i].fails = 0;                // a manual refresh starts the backoff over
  }
  g_refreshing = false;
}

uint8_t          stocksCount()        { return g_count; }
const StockData& stockAt(uint8_t i)   { return g_stocks[i]; }

uint32_t stockRetryInSec(uint8_t i) {
  if (i >= g_count) return 0;
  int32_t left = (int32_t)(g_stocks[i].nextTryMs - millis());
  return left > 0 ? (uint32_t)left / 1000UL : 0;
}

bool stocksAnyValid() {
  for (uint8_t i = 0; i < g_count; i++)
    if (g_stocks[i].valid) return true;
  return false;
}

bool stockDisplayChange(const StockData& d, const TickerSettings& t,
                        float& chg, float& pct, bool* onRange) {
  if (t.changeOnRange && d.sparkCount >= 1 && d.spark[0] > 0 && d.price > 0) {
    chg = d.price - d.spark[0];
    pct = chg / d.spark[0] * 100.0f;
    if (onRange) *onRange = true;
    return true;
  }
  if (onRange) *onRange = false;
  chg = d.change;
  pct = d.changePct;
  return d.hasChange;
}

// ---- URL helpers ----------------------------------------------------------
static String urlEncode(const char* src) {
  static const char* hex = "0123456789ABCDEF";
  String out;
  for (const char* p = src; *p; p++) {
    char c = *p;
    if (isalnum((unsigned char)c) || c == '-' || c == '_' || c == '.' || c == '~') {
      out += c;
    } else {
      out += '%';
      out += hex[(c >> 4) & 0xF];
      out += hex[c & 0xF];
    }
  }
  return out;
}

static String buildWebhookUrl(const Settings& s, const char* symbol) {
  String url = s.ticker.webhookUrl;
  char sep = (url.indexOf('?') >= 0) ? '&' : '?';
  url += sep;
  url += "symbol=" + urlEncode(symbol);
  url += "&range=" + urlEncode(s.ticker.range.c_str());
  url += "&points=" + String(s.ticker.points);
  return url;
}

// Map the chart timeframe to a sensible Yahoo candle interval (mirrors the
// reference n8n workflow so the sparkline has a useful number of points).
static const char* yahooInterval(const String& r) {
  if (r == "1d")  return "5m";
  if (r == "5d")  return "30m";
  if (r == "1mo" || r == "3mo" || r == "6mo" || r == "ytd") return "1d";
  if (r == "1y"  || r == "2y")  return "1wk";
  if (r == "5y"  || r == "10y" || r == "max") return "1mo";
  return "1d";
}

static String buildYahooUrl(const Settings& s, const char* host, const char* symbol) {
  String range = s.ticker.range;
  range.toLowerCase();
  if (range.length() == 0) range = "1d";
  String url = F("https://");
  url += host;
  url += F(YAHOO_CHART_PATH);
  url += urlEncode(symbol);          // e.g. AAPL, NESN.SW, BTC-USD, EURUSD=X
  url += F("?range=");
  url += range;
  url += F("&interval=");
  url += yahooInterval(range);
  return url;
}

// Short, display-safe currency prefix. The built-in bitmap font has no glyphs
// for symbols like €, so non-USD currencies are shown as their ISO code.
static void yahooCurrency(const char* code, char* out, size_t n) {
  if (!code || !code[0]) { out[0] = 0; return; }
  if (!strcmp(code, "USD")) { strlcpy(out, "$", n); return; }
  snprintf(out, n, "%s ", code);     // "CHF 79.73", "EUR 1.08", ...
}

// ---- URL builders: cash.ch --------------------------------------------------
// cash.ch answers hand-written GraphQL sent as a plain GET ?query=... — no
// auth, no cookies, no required headers (see config.h). The symbol is the
// cash.ch listing key (valor-marketId-currencyId).

// Daily closes to request per chart timeframe. The server trims to the newest
// N (max=N) inside a fixed catch-all from/to window, so the device needs no
// clock; asking for more than cash.ch stores (~6 months) just returns it all.
static uint16_t cashRangeDays(const String& r) {
  if (r == "1d")  return 2;          // >=2 points so a line can be drawn
  if (r == "5d")  return 5;
  if (r == "1mo") return 22;
  if (r == "3mo") return 65;
  if (r == "6mo" || r == "ytd") return 130;
  if (r == "1y")  return 260;
  return 400;                        // 2y/5y/max: everything available
}

static String buildCashUrl(const String& query) {
  String url = F("https://" CASH_GQL_HOST CASH_GQL_PATH "?query=");
  url += urlEncode(query.c_str());
  return url;
}

static String buildCashQuoteUrl(const char* symbol) {
  String q = F("query{quoteList(listingKeys:\"");
  q += symbol;
  q += F("\"){quoteList{edges{node{...on Instrument{"
         "lval iNetVperprV perfPercentage mCur mShortName}}}}}}");
  return buildCashUrl(q);
}

static String buildCashChartUrl(const Settings& s, const char* symbol) {
  String q = F("query{integration{solid{chart(listingKey:\"");
  q += symbol;
  q += F("\" frequency:\"1d\" from:\"2020-01-01\" to:\"2100-01-01\" max:\"");
  q += String(cashRangeDays(s.ticker.range));
  q += F("\"){timeserie{prices{close}}}}}}");
  return buildCashUrl(q);
}

static String buildFinnhubUrl(const Settings& s, const char* symbol) {
  String url = F("https://" FINNHUB_HOST FINNHUB_QUOTE_PATH "?symbol=");
  url += urlEncode(symbol);
  url += F("&token=");
  url += urlEncode(s.ticker.finnhubKey.c_str());
  return url;
}

static String buildBinanceUrl(const char* symbol) {
  String url = F("https://" BINANCE_HOST BINANCE_TICKER_PATH "?symbol=");
  url += urlEncode(symbol);
  return url;
}

// Interval for the sparkline, matching yahooInterval's spirit (finer-grained
// for a shorter range) but with Binance's own interval vocabulary.
static const char* binanceInterval(const String& r) {
  if (r == "1d")  return "15m";
  if (r == "5d")  return "1h";
  if (r == "1mo" || r == "3mo" || r == "6mo" || r == "ytd") return "1d";
  if (r == "1y"  || r == "2y")  return "1d";
  if (r == "5y"  || r == "10y" || r == "max") return "1w";
  return "1d";
}

static String buildBinanceKlinesUrl(const Settings& s, const char* symbol) {
  String range = s.ticker.range;
  range.toLowerCase();
  if (range.length() == 0) range = "1d";
  String url = F("https://" BINANCE_HOST "/fapi/v1/klines?symbol=");
  url += urlEncode(symbol);
  url += F("&interval=");
  url += binanceInterval(range);
  url += F("&limit=20");   // parsed by a streaming scanner (parseBinanceKlines): size barely matters
  return url;
}

// ---- URL builder: GitHub static quotes ------------------------------------
// The per-symbol file published by the quotes workflow. Same JSON as a webhook.
static String buildGithubUrl(const char* symbol) {
  String url = F(GH_QUOTES_BASE);
  url += urlEncode(symbol);
  url += F(".json");
  return url;
}

// ---- parse: custom webhook contract ---------------------------------------
static STACK_LEAN bool parseWebhook(const Settings& s, StockData& d, Stream& stream) {
  // Filter so unexpected/large fields don't blow up the heap.
  JsonDocument filter;
  filter["symbol"] = true;
  filter["name"] = true;
  filter["price"] = true;
  filter["currency"] = true;
  filter["change"] = true;
  filter["changePct"] = true;
  filter["range"] = true;
  filter["ok"] = true;
  filter["spark"] = true;

  JsonDocument doc;
  DeserializationError err = deserializeJson(
      doc, stream, DeserializationOption::Filter(filter));
  if (err) return false;

  if (doc["ok"].is<bool>() && doc["ok"].as<bool>() == false) return false;
  if (!doc["price"].is<float>() && !doc["price"].is<int>()) return false;

  float price = doc["price"].as<float>();
  if (isnan(price)) return false;
  d.price = price;

  if (!d.userNamed && doc["name"].is<const char*>())
    strlcpy(d.name, doc["name"].as<const char*>(), MAX_NAME_LEN);
  strlcpy(d.currency, doc["currency"] | "", sizeof(d.currency));

  const char* rng = doc["range"] | s.ticker.range.c_str();
  strlcpy(d.rangeLabel, rng, sizeof(d.rangeLabel));

  bool hasChg = doc["change"].is<float>() || doc["change"].is<int>();
  bool hasPct = doc["changePct"].is<float>() || doc["changePct"].is<int>();
  d.hasChange = hasChg || hasPct;
  if (hasChg) d.change = doc["change"].as<float>();
  if (hasPct) d.changePct = doc["changePct"].as<float>();
  if (d.hasChange) {
    if (!hasPct && hasChg) {               // derive % from absolute change
      float prev = price - d.change;
      d.changePct = (prev != 0) ? (d.change / prev * 100.0f) : 0;
    } else if (hasPct && !hasChg) {        // derive absolute change from %
      d.change = price * d.changePct / (100.0f + d.changePct);
    }
  }

  d.sparkCount = 0;
  if (doc["spark"].is<JsonArrayConst>()) {
    for (JsonVariantConst v : doc["spark"].as<JsonArrayConst>()) {
      if (!v.is<float>() && !v.is<int>()) continue;   // skip nulls, like the other parsers
      if (d.sparkCount >= MAX_SPARK_POINTS) break;
      d.spark[d.sparkCount++] = v.as<float>();
    }
  }

  d.valid = true;
  d.error = false;
  d.lastOkMs = millis();
  return true;
}

// ---- parse: Yahoo Finance chart payload -----------------------------------
// Filter and result handling live in their own out-of-line helpers so the
// ArduinoJson proxy temporaries they need never share the stack with the
// recursive parse below (see STACK_LEAN at the top of this file).
static STACK_LEAN void yahooFilter(JsonDocument& filter) {
  JsonObject fmeta = filter["chart"]["result"][0]["meta"].to<JsonObject>();
  fmeta["regularMarketPrice"] = true;
  fmeta["chartPreviousClose"] = true;
  fmeta["previousClose"]      = true;
  fmeta["currency"]           = true;
  fmeta["shortName"]          = true;
  fmeta["longName"]           = true;
  fmeta["regularMarketTime"]     = true;   // Unix seconds of the last regular-session price — used for the holiday check below
  filter["chart"]["result"][0]["indicators"]["quote"][0]["close"] = true;
}

static STACK_LEAN bool yahooApply(const Settings& s, StockData& d, JsonDocument& doc) {
  JsonObjectConst res  = doc["chart"]["result"][0];
  JsonObjectConst meta = res["meta"];
  if (meta.isNull()) return false;                 // bad symbol => result null
  if (!meta["regularMarketPrice"].is<float>() &&
      !meta["regularMarketPrice"].is<int>()) return false;

  float price = meta["regularMarketPrice"].as<float>();
  if (isnan(price)) return false;
  d.price = price;

  yahooCurrency(meta["currency"] | "", d.currency, sizeof(d.currency));
  d.regularMarketTime = meta["regularMarketTime"] | 0;

  if (!d.userNamed) {
    const char* nm = meta["shortName"] | (meta["longName"] | (const char*)d.symbol);
    if (nm && nm[0]) strlcpy(d.name, nm, MAX_NAME_LEN);
  }

  // Change vs the previous close.
  float prev = NAN;
  if (meta["chartPreviousClose"].is<float>() || meta["chartPreviousClose"].is<int>())
    prev = meta["chartPreviousClose"].as<float>();
  else if (meta["previousClose"].is<float>() || meta["previousClose"].is<int>())
    prev = meta["previousClose"].as<float>();

  if (!isnan(prev) && prev != 0) {
    d.change = price - prev;
    d.changePct = d.change / prev * 100.0f;
    d.hasChange = true;
  } else {
    d.hasChange = false;
  }

  // Extended-hours: NOT sourced here. Confirmed by testing (see /api/status's
  // earlier diagnostic logs) that Yahoo's v8/chart meta never carries
  // marketState/postMarketPrice/preMarketPrice regardless of includePrePost,
  // and the dedicated v7/finance/quote endpoint that does is blocked (401) for
  // this device. extHours/extLabel are left at their cleared defaults here —
  // a Yahoo symbol with SymbolCfg.altSymbol set gets its off-hours price from
  // Binance instead (see stepSymbol's SRC_YAHOO branch), which is the only
  // extended-hours path that's actually reachable.

  String rl = s.ticker.range;
  rl.toUpperCase();
  strlcpy(d.rangeLabel, rl.c_str(), sizeof(d.rangeLabel));

  // Sparkline from indicators.quote[0].close (oldest -> newest; may hold nulls).
  // Downsample on the fly to at most `points` evenly-spaced samples.
  d.sparkCount = 0;
  JsonArrayConst closes = res["indicators"]["quote"][0]["close"];
  uint16_t want = s.ticker.points;
  if (want > MAX_SPARK_POINTS) want = MAX_SPARK_POINTS;
  if (!closes.isNull() && want >= 2) {
    uint16_t valid = 0;
    for (JsonVariantConst v : closes) if (!v.isNull()) valid++;
    if (valid >= 2) {
      if (valid <= want) {
        for (JsonVariantConst v : closes) {
          if (v.isNull()) continue;
          if (d.sparkCount >= MAX_SPARK_POINTS) break;
          d.spark[d.sparkCount++] = v.as<float>();
        }
      } else {
        uint16_t i = 0, k = 0;
        float last = 0;
        for (JsonVariantConst v : closes) {
          if (v.isNull()) continue;
          last = v.as<float>();
          // k-th output maps to valid-index round(k*(valid-1)/(want-1)).
          uint16_t target =
              (uint16_t)(((uint32_t)k * (valid - 1) + (want - 1) / 2) / (want - 1));
          if (i == target && k < want) { d.spark[d.sparkCount++] = last; k++; }
          i++;
        }
        if (d.sparkCount > 0) d.spark[d.sparkCount - 1] = last;  // pin newest
      }
    }
  }

  d.valid = true;
  d.error = false;
  d.lastOkMs = millis();
  return true;
}

static STACK_LEAN bool parseYahoo(const Settings& s, StockData& d, Stream& stream) {
  // Keep only the handful of fields we need; the full payload is large and the
  // `meta` object alone has many nested members we don't care about.
  JsonDocument filter;
  yahooFilter(filter);

  JsonDocument doc;
  DeserializationError err = deserializeJson(
      doc, stream, DeserializationOption::Filter(filter));
  if (err) return false;
  return yahooApply(s, d, doc);
}

// ---- parse: cash.ch quote ---------------------------------------------------
// {"data":{"quoteList":{"quoteList":{"edges":[{"node":{"lval":"1086.51",
//  "iNetVperprV":"7.36","perfPercentage":"0.68","mCur":"USD",...}}]}}}}
// Numeric fields arrive as JSON *strings*, so read them as text and atof().
// Filter and result handling live in their own out-of-line helpers so the
// ArduinoJson proxy temporaries they need never share the stack with the
// recursive parse below (see STACK_LEAN at the top of this file).
static STACK_LEAN void cashQuoteFilter(JsonDocument& filter) {
  JsonObject node =
      filter["data"]["quoteList"]["quoteList"]["edges"][0]["node"].to<JsonObject>();
  node["lval"]           = true;   // last value (price)
  node["iNetVperprV"]    = true;   // absolute day change
  node["perfPercentage"] = true;   // day change in %
  node["mCur"]           = true;
  node["mShortName"]     = true;
}

static STACK_LEAN bool cashQuoteApply(const Settings& s, StockData& d, JsonDocument& doc) {
  JsonObjectConst n = doc["data"]["quoteList"]["quoteList"]["edges"][0]["node"];
  const char* lval = n["lval"] | "";       // empty => unknown key / no fix yet
  if (!lval[0]) return false;
  float price = atof(lval);
  if (isnan(price) || price <= 0) return false;
  d.price = price;

  yahooCurrency(n["mCur"] | "", d.currency, sizeof(d.currency));

  if (!d.userNamed) {
    const char* nm = n["mShortName"] | (const char*)d.symbol;
    if (nm && nm[0]) strlcpy(d.name, nm, MAX_NAME_LEN);
  }

  const char* chg = n["iNetVperprV"]    | "";
  const char* pct = n["perfPercentage"] | "";
  d.hasChange = chg[0] || pct[0];
  if (d.hasChange) {
    d.change    = atof(chg);
    d.changePct = pct[0] ? atof(pct) : 0;
    if (!pct[0]) {                          // derive % from the absolute change
      float prev = price - d.change;
      d.changePct = (prev != 0) ? (d.change / prev * 100.0f) : 0;
    }
  }

  String rl = s.ticker.range;
  rl.toUpperCase();
  strlcpy(d.rangeLabel, rl.c_str(), sizeof(d.rangeLabel));

  d.valid = true;
  d.error = false;
  d.lastOkMs = millis();
  return true;
}

static STACK_LEAN bool parseCashQuote(const Settings& s, StockData& d, Stream& stream) {
  JsonDocument filter;
  cashQuoteFilter(filter);

  JsonDocument doc;
  DeserializationError err = deserializeJson(
      doc, stream, DeserializationOption::Filter(filter));
  if (err) return false;
  return cashQuoteApply(s, d, doc);
}

// ---- parse: Finnhub quote endpoint ------------------------------------------
// {"c":192.35,"d":1.20,"dp":0.63,"h":193.0,"l":190.1,"o":191.0,"pc":191.15,"t":1699999999}
// `c` is Finnhub's definition of "current price" — the latest tradable quote,
// which is the whole point of this source: unlike the Yahoo chart endpoint's
// regularMarketPrice, it moves during pre/post-market instead of freezing at
// the last regular-session trade. No sparkline: the free tier's candle
// endpoint isn't available without a paid plan, so Finnhub symbols show price
// + change only.
static STACK_LEAN bool parseFinnhubQuote(const Settings& s, StockData& d, Stream& stream) {
  JsonDocument filter;
  filter["c"] = true;
  filter["d"] = true;
  filter["dp"] = true;

  JsonDocument doc;
  DeserializationError err = deserializeJson(
      doc, stream, DeserializationOption::Filter(filter));
  if (err) return false;

  if (!(doc["c"].is<float>() || doc["c"].is<int>())) return false;
  float price = doc["c"].as<float>();
  if (isnan(price) || price <= 0) return false;   // Finnhub returns all-zero for an unknown symbol
  d.price = price;

  if (doc["dp"].is<float>() || doc["dp"].is<int>()) {
    d.changePct = doc["dp"].as<float>();
    d.change = doc["d"] | 0.0f;
    d.hasChange = true;
  } else {
    d.hasChange = false;
  }

  if (!d.userNamed && !d.name[0]) strlcpy(d.name, d.symbol, MAX_NAME_LEN);   // Finnhub's quote has no company name

  String rl = s.ticker.range;
  rl.toUpperCase();
  strlcpy(d.rangeLabel, rl.c_str(), sizeof(d.rangeLabel));

  d.valid = true;
  d.error = false;
  d.lastOkMs = millis();
  return true;
}

// Binance /fapi/v1/ticker/24hr — all the numeric fields arrive as JSON
// *strings* (Binance convention across their whole API), same as cash.ch
// above: read as text and atof(), not as numbers.
static STACK_LEAN bool parseBinanceQuote(const Settings& s, StockData& d, Stream& stream) {
  JsonDocument filter;
  filter["lastPrice"] = true;
  filter["priceChange"] = true;
  filter["priceChangePercent"] = true;

  JsonDocument doc;
  DeserializationError err = deserializeJson(
      doc, stream, DeserializationOption::Filter(filter));
  if (err) return false;

  const char* lp = doc["lastPrice"] | "";
  if (!lp[0]) return false;   // e.g. {"code":-1121,"msg":"Invalid symbol."} for a typo'd symbol
  float price = atof(lp);
  if (isnan(price) || price <= 0) return false;
  d.price = price;

  const char* pct = doc["priceChangePercent"] | "";
  if (pct[0]) {
    d.changePct = atof(pct);
    d.change = atof(doc["priceChange"] | "0");
    d.hasChange = true;
  } else {
    d.hasChange = false;
  }

  if (!d.userNamed && !d.name[0]) strlcpy(d.name, d.symbol, MAX_NAME_LEN);   // Binance's ticker has no company name
  if (!d.currency[0]) strlcpy(d.currency, "$", sizeof(d.currency));          // USDT-margined ~= USD for display

  String rl2 = s.ticker.range;
  rl2.toUpperCase();
  strlcpy(d.rangeLabel, rl2.c_str(), sizeof(d.rangeLabel));

  d.valid = true;
  d.error = false;
  d.lastOkMs = millis();
  return true;
}

// Binance /fapi/v1/klines — each candle is a 12-element array; index 4 is the
// close price (as a string, same convention as the quote endpoint):
//   [[1499040000000,"0.01634790","0.80000000","0.01575800","0.01577100",...],...]
//
// Scanned straight off the stream, one character at a time, keeping nothing
// but the close price being read (v2.9.44). It used to go through a full,
// unfiltered JsonDocument -- 20 candles x 12 fields, every one of them a
// string -- which on top of the ~10 KB a Binance TLS connection already holds
// could leave the heap all but empty while the body was parsed. That is what
// the crashes logged in September 2026 turned out to be: the WiFi SDK's
// ieee80211_setup_ratetable() starts with pvPortZalloc(212) and memcpy()s into
// the result without a NULL check (seen in the SDK's own disassembly), so the
// moment it re-read the router's beacon while the heap was exhausted, it
// wrote to address 0 (Exception 29, epc 0x4000df64 = memcpy). Every logged
// crash happened while a fetch's response was being read ("act 7").
static STACK_LEAN bool parseBinanceKlines(StockData& d, Stream& stream) {
  const uint32_t deadline = millis() + 8000;   // the body is ~3 KB; don't hang on a stalled stream
  uint8_t depth  = 0;       // bracket depth: 1 = the outer array, 2 = inside one candle
  uint8_t field  = 0;       // column index within the current candle
  bool    inStr  = false;
  bool    started = false;
  bool    done   = false;
  uint8_t count  = 0;
  char    val[24];
  uint8_t vlen   = 0;

  while (!done && (int32_t)(millis() - deadline) < 0) {
    int c = stream.read();
    if (c < 0) { delay(1); continue; }            // nothing buffered yet
    if (!started) {
      if (c == ' ' || c == '\r' || c == '\n' || c == '\t') continue;
      if (c != '[') return false;                 // e.g. {"code":-1121,"msg":"Invalid symbol."}
      started = true;
    }
    if (c == '"') { inStr = !inStr; continue; }
    if (inStr) {
      if (depth == 2 && field == 4 && vlen < sizeof(val) - 1) val[vlen++] = (char)c;
      continue;
    }
    switch (c) {
      case '[':
        depth++;
        if (depth == 2) { field = 0; vlen = 0; }
        break;
      case ']':
        if (depth == 2 && vlen) {
          val[vlen] = 0;
          if (count < MAX_SPARK_POINTS) d.spark[count++] = atof(val);
        }
        if (depth) depth--;
        if (depth == 0) done = true;
        break;
      case ',':
        if (depth == 2) field++;
        break;
      default:                                    // an unquoted number, just in case
        if (depth == 2 && field == 4 && vlen < sizeof(val) - 1 &&
            c != ' ' && c != '\r' && c != '\n' && c != '\t') val[vlen++] = (char)c;
        break;
    }
  }
  if (!done || count == 0) return false;          // keep the previous sparkline
  d.sparkCount = count;
  return true;
}

// ---- parse: cash.ch daily-close series --------------------------------------
// {"data":{"integration":{"solid":{"chart":{"timeserie":{"prices":
//  [{"close":998.45},...]}}}}}} — closes are real JSON numbers here (unlike
// the quote), oldest -> newest. Downsampling mirrors the Yahoo parser.
// Filter and result handling live in their own out-of-line helpers so the
// ArduinoJson proxy temporaries they need never share the stack with the
// recursive parse below (see STACK_LEAN at the top of this file).
static STACK_LEAN void cashChartFilter(JsonDocument& filter) {
  filter["data"]["integration"]["solid"]["chart"]["timeserie"]["prices"][0]["close"] = true;
}

static STACK_LEAN bool cashChartApply(const Settings& s, StockData& d, JsonDocument& doc) {
  JsonArrayConst prices =
      doc["data"]["integration"]["solid"]["chart"]["timeserie"]["prices"];
  if (prices.isNull()) return false;         // unknown key / empty series

  uint16_t want = s.ticker.points;
  if (want > MAX_SPARK_POINTS) want = MAX_SPARK_POINTS;
  if (want < 2) return true;                 // chart not wanted; keep quote data

  uint16_t valid = 0;
  for (JsonObjectConst p : prices)
    if (p["close"].is<float>() || p["close"].is<int>()) valid++;
  if (valid < 2) return false;               // keep the previous sparkline

  d.sparkCount = 0;
  if (valid <= want) {
    for (JsonObjectConst p : prices) {
      if (!p["close"].is<float>() && !p["close"].is<int>()) continue;
      if (d.sparkCount >= MAX_SPARK_POINTS) break;
      d.spark[d.sparkCount++] = p["close"].as<float>();
    }
  } else {
    uint16_t i = 0, k = 0;
    float last = 0;
    for (JsonObjectConst p : prices) {
      if (!p["close"].is<float>() && !p["close"].is<int>()) continue;
      last = p["close"].as<float>();
      // k-th output maps to valid-index round(k*(valid-1)/(want-1)).
      uint16_t target =
          (uint16_t)(((uint32_t)k * (valid - 1) + (want - 1) / 2) / (want - 1));
      if (i == target && k < want) { d.spark[d.sparkCount++] = last; k++; }
      i++;
    }
    if (d.sparkCount > 0) d.spark[d.sparkCount - 1] = last;  // pin newest
  }
  return true;
}

static STACK_LEAN bool parseCashChart(const Settings& s, StockData& d, Stream& stream) {
  JsonDocument filter;
  cashChartFilter(filter);

  JsonDocument doc;
  DeserializationError err = deserializeJson(
      doc, stream, DeserializationOption::Filter(filter));
  if (err) return false;
  return cashChartApply(s, d, doc);
}

// ---- one HTTP(S) GET + parse ----------------------------------------------
enum ParseKind : uint8_t { PARSE_WEBHOOK, PARSE_YAHOO, PARSE_CASH_QUOTE, PARSE_CASH_CHART, PARSE_GITHUB, PARSE_FINNHUB, PARSE_BINANCE, PARSE_BINANCE_KLINES };

// cash.ch is the only host we let negotiate ECDHE, and only the first handshake
// pays for it: this session resumes the rest for ~23 h.
static TlsSession g_cashSession;

static bool fetchUrl(const Settings& s, const String& url, ParseKind kind, StockData& d,
                      bool trySmallBuf = false) {
  bool https = url.startsWith("https://");
  bool cash = (kind == PARSE_CASH_QUOTE || kind == PARSE_CASH_CHART);
  bool finnhub = (kind == PARSE_FINNHUB);
  bool binance = (kind == PARSE_BINANCE || kind == PARSE_BINANCE_KLINES);
  bool yahoo   = (kind == PARSE_YAHOO);

  std::unique_ptr<NetClient> client;
  if (https) {
    // Per-source TLS shaping (ESP8266; the ESP32 ignores the hints):
    //  - cash.ch: must do ECDHE. Keep it cheap — 512 B buffers (it honors MFLN)
    //    and session resumption, and require a large CONTIGUOUS free block up
    //    front so a fragmented heap skips the fetch instead of crashing inside
    //    the handshake. The full cipher list (default) is left on for it.
    //  - finnhub.io / fapi.binance.com: also need the full (ECDHE-capable)
    //    cipher list — like most current API hosts they don't offer the cheap
    //    static-RSA suites the block below relies on. No MFLN assumption or
    //    session resumption (unlike cash.ch) since we haven't confirmed either
    //    honors it; sized generously by default (see the weather feature's
    //    Open-Meteo bug for what happens when this buffer is too small) — but
    //    the caller can ask for a much smaller trial buffer first (trySmallBuf)
    //    when the heap is too fragmented to clear the generous size. Same
    //    can't-make-it-worse reasoning as OtaUpdate.cpp's boot-time downloader:
    //    the gate below scales with the buffer via that same proven formula
    //    (rxBuf+1024 contiguous), so a too-small buffer just fails the
    //    connection cleanly (dbgLastHttpCode goes negative) and the caller
    //    retries with the known-good 5120B/13500B pair on the very next tick.
    //  - Yahoo: same branch as finnhub.io / fapi.binance.com. Since December 2026
    //    Yahoo refuses every static-RSA suite (handshake failure, alert 40) and
    //    accepts only ECDHE with AES-GCM or ChaCha20, so the cheap list below made
    //    every Yahoo fetch fail to connect (dbgLastHttpCode -1). It does honor
    //    MFLN, so the small trial buffer works for it too. Same diagnosis upstream:
    //    giovi321/smalltv-mod#239.
    //  - GitHub / webhook: forced to the cheap static-RSA suites, so those
    //    handshakes stay as light as the old BASIC build
    //    (raw.githubusercontent.com still accepts them).
    if (cash) {
      if (platformMaxFreeBlock() < 16000) { d.dbgLastHttpCode = -1000; return false; }   // largest contiguous block, not total
      client.reset(platformMakeSecureClient(512, &g_cashSession, 512, /*cheapCiphers=*/false));
    } else if (finnhub || binance || yahoo) {
      // 13500 for the full 5120B buffer was lowered from the original 16000:
      // months of /api/status samples never once showed a crash from
      // attempting this handshake, just repeated skips whenever maxblk sat in
      // the 14000s — a healthy value on this device, just short of the
      // original (guessed, not measured) margin. trySmallBuf goes further:
      // a 3072B trial buffer, gated the same way OtaUpdate.cpp's downloader
      // gates its own small-buffer-first try (rxBuf+1024 contiguous) rather
      // than this branch's own untested-at-small-sizes 13500 constant.
      uint16_t rxBuf = trySmallBuf ? 3072 : 5120;
      uint32_t needBlk = trySmallBuf ? (uint32_t)rxBuf + 1024 : 13500;
      if (platformMaxFreeBlock() < needBlk) { d.dbgLastHttpCode = -1000; return false; }
      client.reset(platformMakeSecureClient(rxBuf, nullptr, 512, /*cheapCiphers=*/false));
    } else {
      // raw.githubusercontent.com sends a ~4 KB cert record and won't negotiate
      // MFLN, so it needs a bigger receive buffer than the webhook's.
      uint16_t rx = (kind == PARSE_GITHUB) ? GH_QUOTES_RXBUF : 2048;
      if (ESP.getFreeHeap() < (uint32_t)rx + 12000) { d.dbgLastHttpCode = -1000; return false; }
      client.reset(platformMakeSecureClient(rx, nullptr, 512, /*cheapCiphers=*/true));
    }
  } else {
    client.reset(new WiFiClient());
  }

  std::unique_ptr<HTTPClient> httpOwner(new (std::nothrow) HTTPClient());   // heap, not stack (see STACK_LEAN)
  if (!httpOwner) { d.dbgLastHttpCode = -1001; return false; }
  HTTPClient& http = *httpOwner;
  http.setTimeout(s.httpTimeout);
  http.setReuse(false);
  // HTTP/1.0 so the server can't reply with chunked framing: the parsers read
  // the raw stream via getStream(), which neither core de-chunks. Yahoo chunks
  // its HTTP/1.1 responses, which broke Yahoo tickers on the ESP32 targets.
  http.useHTTP10(true);
  if (!http.begin(*client, url)) { d.dbgLastHttpCode = -900; return false; }
  http.addHeader("Accept", "application/json");
  if (kind == PARSE_YAHOO) {
    http.setUserAgent(F(YAHOO_USER_AGENT));   // empty UA => HTTP 429 from Yahoo
    http.setFollowRedirects(HTTPC_STRICT_FOLLOW_REDIRECTS);
  } else if (kind == PARSE_GITHUB) {
    http.setUserAgent(F(FW_NAME));            // GitHub rejects an empty UA
  } else if (kind == PARSE_FINNHUB) {
    http.setUserAgent(F(FW_NAME));
  } else if (kind == PARSE_BINANCE) {
    http.setUserAgent(F(FW_NAME));
  } else if (kind == PARSE_BINANCE_KLINES) {
    http.setUserAgent(F(FW_NAME));
  } else if (kind != PARSE_WEBHOOK) {
    http.setUserAgent(F(CASH_USER_AGENT));    // cash.ch requires none; sent to be identifiable
  }

  crashActivity(ACT_TLS_CONNECT);
  int code = http.GET();
  crashActivity(ACT_MODE);
  d.dbgLastHttpCode = (int16_t)code;   // diagnostic: surfaced via /api/status regardless of source
  if (code != HTTP_CODE_OK) {
    http.end();
    return false;
  }

  // Heap floor for the parse (v2.9.44, see parseBinanceKlines above for the
  // crash this guards against): with the TLS connection's buffers already
  // allocated, the WiFi SDK still needs a few KB of its own at any moment --
  // it does not survive a failed allocation -- so a JSON document is never
  // built on top of a heap that's already this low. (The klines scanner
  // allocates nothing and is exempt.)
  if (kind != PARSE_BINANCE_KLINES && ESP.getFreeHeap() < PARSE_MIN_FREE_HEAP) {
    d.dbgLastHttpCode = -1002;
    http.end();
    return false;
  }

  bool ok;
  crashActivity(ACT_BODY_READ);
  switch (kind) {
    case PARSE_YAHOO:      ok = parseYahoo(s, d, http.getStream());     break;
    case PARSE_CASH_QUOTE: ok = parseCashQuote(s, d, http.getStream()); break;
    case PARSE_CASH_CHART: ok = parseCashChart(s, d, http.getStream()); break;
    case PARSE_FINNHUB:    ok = parseFinnhubQuote(s, d, http.getStream()); break;
    case PARSE_BINANCE:    ok = parseBinanceQuote(s, d, http.getStream()); break;
    case PARSE_BINANCE_KLINES: ok = parseBinanceKlines(d, http.getStream()); break;
    default:               ok = parseWebhook(s, d, http.getStream());   break;  // webhook + github: same JSON
  }
  crashActivity(ACT_MODE);
  if (!ok) d.dbgLastHttpCode = -800;   // 200 OK but the body didn't parse the way this source expects
  http.end();
  return ok;
}

// ---- fetch one symbol, one network request per call -----------------------
// A symbol may need several requests (Yahoo mirror retry; cash.ch quote, its
// retry, then the chart). Each is a separate step so only ONE TLS handshake
// runs per service() call: a full-BearSSL ECDHE handshake takes ~1 s on the
// ESP8266, and chaining two or three in one loop() iteration starved the web
// server and tripped the watchdog. g_fetchPhase tracks the step for g_fetchIdx
// (declared up near g_fetchIdx itself — stocksInit() needs to reset both).

// Returns true when this symbol is finished (caller advances to the next).
static bool stepSymbol(const Settings& s, StockData& d) {
  if (d.source == SRC_YAHOO) {
    // Off-hours hand-off to Binance (SymbolCfg.altSymbol) — see the US-hours
    // helper above and config.h's BINANCE_HOST comment. Phased like
    // SRC_BINANCE below (quote, then klines): skips the whole Yahoo
    // chart/quote dance while the US market's closed, and resumes it
    // automatically (fresh sparkline included) once usMarketRegularHoursNow()
    // flips back.
    if (d.altSymbol[0] && !usMarketRegularHoursNow()) {
      if (g_fetchPhase == 0) {
        // Try the small trial buffer first — this off-hours hand-off fires on
        // every poll while the US market's closed, so a fragmented heap
        // shouldn't mean this ticker just never gets a quote all weekend. A
        // too-small buffer fails the connection (dbgLastHttpCode goes
        // negative) rather than corrupting anything; phase 2 below retries
        // with the original, proven buffer on the very next tick when that
        // happens — a real HTTP response (bad symbol, etc.) is not retried.
        bool ok = fetchUrl(s, buildBinanceUrl(d.altSymbol), PARSE_BINANCE, d, /*trySmallBuf=*/true);
        if (ok) {
          d.extHours = true;
          strlcpy(d.extLabel, "24/7", sizeof(d.extLabel));
          g_fetchPhase = 1;
          return false;   // sparkline next tick — same one-request-per-tick rule as elsewhere
        }
        if (d.dbgLastHttpCode < 0) { g_fetchPhase = 2; return false; }
        d.error = true; return true;
      }
      if (g_fetchPhase == 2) {   // retry with the original, larger trial buffer
        if (!fetchUrl(s, buildBinanceUrl(d.altSymbol), PARSE_BINANCE, d)) { d.error = true; return true; }
        d.extHours = true;
        strlcpy(d.extLabel, "24/7", sizeof(d.extLabel));
        g_fetchPhase = 1;
        return false;
      }
      // phase 1: sparkline (from the Binance altSymbol), best-effort — a miss
      // here isn't an error, `d` already has a valid price from an earlier phase.
      if (s.ticker.showChart && s.ticker.points >= 2)
        fetchUrl(s, buildBinanceKlinesUrl(s, d.altSymbol), PARSE_BINANCE_KLINES, d);
      return true;
    }
    if (g_fetchPhase == 0 || g_fetchPhase == 1) {
      const char* host = (g_fetchPhase == 0) ? YAHOO_CHART_HOST1 : YAHOO_CHART_HOST2;
      // Small trial buffer first, the proven one on the mirror retry (same
      // reasoning as the Finnhub/Binance branches below).
      if (!fetchUrl(s, buildYahooUrl(s, host, d.symbol), PARSE_YAHOO, d, /*trySmallBuf=*/g_fetchPhase == 0)) {
        if (g_fetchPhase == 0) { g_fetchPhase = 1; return false; }   // transient drop: retry the mirror next tick
        d.error = true;
        return true;
      }
      // Holiday check, without hardcoding a calendar: our hours math above
      // said "should be open", but if regularMarketTime — just refreshed by
      // the fetch above — is still >18h old, today's session demonstrably
      // hasn't produced a fresh trade. Rechecked on every cycle (not just
      // once), so the moment a real session actually opens this notices
      // within one poll interval, rather than getting stuck showing Binance
      // for the rest of the day once a holiday is (correctly) detected.
      bool stale = d.regularMarketTime &&
                   ((uint32_t)time(nullptr) - d.regularMarketTime) > 18UL * 3600UL;
      if (d.altSymbol[0] && stale) { g_fetchPhase = 3; return false; }
      return true;   // regular Yahoo price is good as-is — no more phases needed
    }
    if (g_fetchPhase == 3) {   // holiday hand-off — see the staleness check above
      bool ok = fetchUrl(s, buildBinanceUrl(d.altSymbol), PARSE_BINANCE, d);
      if (!ok) return true;    // leave Yahoo's (stale but valid) price in place rather than erroring
      d.extHours = true;
      strlcpy(d.extLabel, "24/7", sizeof(d.extLabel));
      g_fetchPhase = 4;
      return false;   // sparkline next tick
    }
    // phase 4: sparkline for the holiday hand-off, same as phase 1 above.
    if (s.ticker.showChart && s.ticker.points >= 2)
      fetchUrl(s, buildBinanceKlinesUrl(s, d.altSymbol), PARSE_BINANCE_KLINES, d);
    return true;
  }

  if (d.source == SRC_CASH) {
    if (g_fetchPhase == 0) {            // quote: price + day change (~200 B)
      if (fetchUrl(s, buildCashQuoteUrl(d.symbol), PARSE_CASH_QUOTE, d)) { g_fetchPhase = 2; return false; }
      g_fetchPhase = 1;                 // retry the quote next tick
      return false;
    }
    if (g_fetchPhase == 1) {
      if (!fetchUrl(s, buildCashQuoteUrl(d.symbol), PARSE_CASH_QUOTE, d)) { d.error = true; return true; }
      g_fetchPhase = 2;
      return false;
    }
    // phase 2: sparkline series; its failure is non-fatal (stale chart beats
    // none). Also fetched with the chart hidden when the range-based change
    // needs the series' first point — but not when nothing on the device
    // would show it (cash TLS requests are expensive on the ESP8266).
    if ((s.ticker.showChart || (s.ticker.changeOnRange && s.ticker.showChange)) &&
        s.ticker.points >= 2)
      fetchUrl(s, buildCashChartUrl(s, d.symbol), PARSE_CASH_CHART, d);
    return true;
  }

  if (d.source == SRC_GHUB) {           // static per-symbol JSON from the repo
    if (!fetchUrl(s, buildGithubUrl(d.symbol), PARSE_GITHUB, d)) d.error = true;
    return true;
  }

  if (d.source == SRC_FINNHUB) {
    if (s.ticker.finnhubKey.length() < 4) { d.error = true; return true; }   // no key set yet
    if (g_fetchPhase == 0) {
      // Small-buffer-first, same reasoning as the Yahoo off-hours hand-off
      // above: a too-small buffer just fails the connection cleanly, so
      // phase 1 retries with the original buffer on the next tick if needed.
      bool ok = fetchUrl(s, buildFinnhubUrl(s, d.symbol), PARSE_FINNHUB, d, /*trySmallBuf=*/true);
      if (ok) return true;
      if (d.dbgLastHttpCode < 0) { g_fetchPhase = 1; return false; }
      d.error = true; return true;
    }
    // phase 1: retry once with the original, larger trial buffer
    if (!fetchUrl(s, buildFinnhubUrl(s, d.symbol), PARSE_FINNHUB, d)) d.error = true;
    return true;
  }

  if (d.source == SRC_BINANCE) {
    if (g_fetchPhase == 0) {
      // Small-buffer-first, same reasoning as the Yahoo off-hours hand-off
      // above: a too-small buffer just fails the connection, so phase 2
      // retries with the original buffer on the next tick if needed.
      bool ok = fetchUrl(s, buildBinanceUrl(d.symbol), PARSE_BINANCE, d, /*trySmallBuf=*/true);
      if (ok) { g_fetchPhase = 1; return false; }
      if (d.dbgLastHttpCode < 0) { g_fetchPhase = 2; return false; }
      d.error = true; return true;
    }
    if (g_fetchPhase == 2) {   // retry with the original, larger trial buffer
      if (!fetchUrl(s, buildBinanceUrl(d.symbol), PARSE_BINANCE, d)) { d.error = true; return true; }
      g_fetchPhase = 1;
      return false;
    }
    // phase 1: sparkline; failure is non-fatal (no chart beats none, same as
    // cash.ch's phase 2 above), and skipped entirely when nothing would show
    // it — a Binance TLS request isn't free on this chip.
    if (s.ticker.showChart && s.ticker.points >= 2)
      fetchUrl(s, buildBinanceKlinesUrl(s, d.symbol), PARSE_BINANCE_KLINES, d);
    return true;
  }

  if (s.ticker.webhookUrl.length() < 8) { d.error = true; return true; }
  if (!fetchUrl(s, buildWebhookUrl(s, d.symbol), PARSE_WEBHOOK, d)) d.error = true;
  return true;
}

// How long until this symbol is fetched again. A good fetch waits the poll
// interval; a failed one comes back on a short, doubling backoff (typically a
// cash fetch skipped because the heap was momentarily too fragmented for TLS,
// which recovers within seconds). The backoff is capped at the poll interval so
// a genuinely dead symbol settles into the normal cadence and keeps retrying
// there — it is never given up on.
static uint32_t symbolPeriodMs(const Settings& s, const StockData& d) {
  uint32_t poll = (uint32_t)s.ticker.pollSec * 1000UL;
  if (!d.error || d.fails > TICKER_RETRY_MAX) return poll;   // ladder spent -> normal cadence
  uint32_t back = (uint32_t)TICKER_RETRY_SEC * 1000UL;
  for (uint8_t i = 1; i < d.fails; i++) back <<= 1;          // 12 s, 24, 48, 96
  return back < poll ? back : poll;                          // never slower than a good fetch
}

// ---------------------------------------------------------------------------
// Shared USD/KRW rate for Settings.ticker.showKrw (see StockClient.h). Reuses
// the Yahoo chart plumbing above with a private StockData that is never one
// of the user's configured symbols — just a place to land KRW=X's price.
static StockData g_fx;
static bool      g_fxInited = false;
static uint32_t  g_fxNextMs = 0;

float fxUsdKrw() { return g_fx.valid ? g_fx.price : 0.0f; }

void fxService(const Settings& s) {
  if (!s.ticker.showKrw) return;
  if (g_refreshing) return;   // don't stack a 2nd TLS handshake onto an in-progress symbol refresh this tick
  if (!g_fxInited) {
    g_fx.clear();
    strlcpy(g_fx.symbol, "KRW=X", sizeof(g_fx.symbol));
    g_fxInited = true;
    g_fxNextMs = millis();
  }
  if ((int32_t)(millis() - g_fxNextMs) < 0) return;
  g_fxNextMs = millis() + 30UL * 60UL * 1000UL;   // 30 min — a spot rate doesn't need to be fresher

  if (!fetchUrl(s, buildYahooUrl(s, YAHOO_CHART_HOST1, "KRW=X"), PARSE_YAHOO, g_fx, /*trySmallBuf=*/true))
    fetchUrl(s, buildYahooUrl(s, YAHOO_CHART_HOST2, "KRW=X"), PARSE_YAHOO, g_fx);   // one mirror retry, same tick's worth of budget as a symbol gets
}

// True once the symbol's own due time has passed (millis()-safe subtraction).
static bool symbolDue(const StockData& d) {
  return (int32_t)(millis() - d.nextTryMs) >= 0;
}

// ---------------------------------------------------------------------------
void stocksService(const Settings& s) {
  if (g_count == 0) return;

  // A pass starts as soon as ANY symbol is due, and visits only the symbols
  // that are due. A failing ticker on its 12 s backoff therefore no longer
  // drags the healthy ones through an extra TLS handshake each time round.
  if (!g_refreshing) {
    uint8_t first = g_count;
    for (uint8_t i = 0; i < g_count; i++)
      if (symbolDue(g_stocks[i])) { first = i; break; }
    if (first >= g_count) return;
    g_refreshing = true;
    g_fetchIdx = first;
    g_fetchPhase = 0;
  }

  while (g_fetchIdx < g_count && !symbolDue(g_stocks[g_fetchIdx])) g_fetchIdx++;

  // One network request per call so net/web/display keep getting serviced
  // between the (slow, on the ESP8266) TLS handshakes.
  if (g_fetchIdx < g_count) {
    StockData& d = g_stocks[g_fetchIdx];
    if (stepSymbol(s, d)) {          // symbol finished -> schedule it, move on
      if (d.error) { if (d.fails < 250) d.fails++; }
      else         { d.fails = 0; }
      d.nextTryMs = millis() + symbolPeriodMs(s, d);
      g_fetchIdx++;
      g_fetchPhase = 0;
    }
    return;
  }

  g_refreshing = false;
}

bool tickerNeedsClock(const Settings& s) {
  for (uint8_t i = 0; i < s.ticker.symbolCount; i++)
    if (!s.ticker.symbols[i].hidden && s.ticker.symbols[i].source == SRC_YAHOO && s.ticker.symbols[i].altSymbol[0]) return true;
  return false;
}