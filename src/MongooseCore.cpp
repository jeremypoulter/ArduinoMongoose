
#if defined(ENABLE_DEBUG) && !defined(ENABLE_DEBUG_MONGOOSE_CORE)
#undef ENABLE_DEBUG
#endif

#include <string.h>
#include <utility>

#include <MicroDebug.h>

#include "MongooseCore.h"

#ifdef ARDUINO
#ifdef ESP32
#include <WiFi.h>
#ifdef ENABLE_WIRED_ETHERNET
#include <ETH.h>
#endif
#elif defined(ESP8266)
#include <ESP8266WiFi.h>
#endif
#endif // ARDUINO

std::recursive_mutex MongooseCore::_mutex;

MongooseCore::MongooseCore() : 
  _rootCa(ARDUINO_MONGOOSE_DEFAULT_ROOT_CA),
  _rootCaCallback([this]() -> const char * { return _rootCa; }),
  _nameserverCount(0),
  _activeNameserver(0),
  _lastFailover(0),
  mgr({0}),
  _wakeup(nullptr)
{
  memset(_nameserver, 0, sizeof(_nameserver));
  _active[0] = '\0';
}

void MongooseCore::begin() 
{
  Guard guard;
  mg_mgr_init(&mgr);
  if(mg_wakeup_init(&mgr)) {
    _wakeup = mgr.conns;
    if(_wakeup) {
      _wakeup->pfn = wakeupHandler;
      _wakeup->pfn_data = this;
    }
  }

  ipConfigChanged();

  // mg_mgr_init() resets dns4.url to its own default, and ipConfigChanged()
  // only puts it back on platforms with WiFi/ETH -- everywhere else its body
  // compiles away. Without this, servers set before begin(), or kept across an
  // end()/begin(), are silently dropped and lookups go to the built-in
  // default. useNameserver() is a no-op when nothing is configured, which
  // leaves the default in place as before.
  useNameserver(_activeNameserver);
}

void MongooseCore::end() 
{
  Guard guard;
  mg_mgr_free(&mgr);
  _wakeup = nullptr;
  _posted.clear();
}

void MongooseCore::poll(int timeout_ms) 
{
  Guard guard;
  mg_mgr_poll(&mgr, timeout_ms);
}

struct mg_mgr *MongooseCore::getMgr()
{
  return &mgr;
}

bool MongooseCore::post(std::function<void()> callback)
{
  if(!callback) {
    return false;
  }

  Guard guard;
  if(!_wakeup) {
    return false;
  }
  _posted.push_back(std::move(callback));
  static const char wakeupMarker = 0;
  if(!mg_wakeup(&mgr, _wakeup->id, &wakeupMarker, 0)) {
    _posted.pop_back();
    return false;
  }
  return true;
}

void MongooseCore::wakeupHandler(struct mg_connection *nc, int ev, void *)
{
  if(ev != MG_EV_WAKEUP) {
    return;
  }

  MongooseCore *core = static_cast<MongooseCore *>(nc->pfn_data);
  while(!core->_posted.empty()) {
    std::function<void()> callback = std::move(core->_posted.front());
    core->_posted.pop_front();
    callback();
  }
}

void MongooseCore::ipConfigChanged() 
{
  Guard guard;
#ifdef ARDUINO
#if defined(ESP32) || defined(ESP8266)
  IPAddress dns[MONGOOSE_NAMESERVERS];
  for(int i = 0; i < MONGOOSE_NAMESERVERS; i++) {
    dns[i] = WiFi.dnsIP(i);
  }
#if defined(ESP32) && defined(ENABLE_WIRED_ETHERNET)
  if(IPAddress(0, 0, 0, 0) == dns[0]) {
    for(int i = 0; i < MONGOOSE_NAMESERVERS; i++) {
      dns[i] = ETH.dnsIP(i);
    }
  }
#endif
  char url[MONGOOSE_NAMESERVERS][MONGOOSE_NAMESERVER_LEN];
  const char *urls[MONGOOSE_NAMESERVERS] = {nullptr};
  IPAddress kept[MONGOOSE_NAMESERVERS];
  size_t n = 0;
  for(int i = 0; i < MONGOOSE_NAMESERVERS; i++) {
    if(IPAddress(0, 0, 0, 0) == dns[i]) {
      continue;
    }
    // Drop duplicates against everything kept so far, not just the first:
    // an interface reporting the same resolver in two slots would otherwise
    // get a "failover" that lands straight back on the server that timed out.
    bool seen = false;
    for(size_t j = 0; j < n && !seen; j++) {
      seen = (kept[j] == dns[i]);
    }
    if(seen) {
      continue;
    }
    snprintf(url[n], sizeof(url[n]), "udp://%s:53", dns[i].toString().c_str());
    urls[n] = url[n];
    kept[n] = dns[i];
    n++;
  }
  setNameservers(urls, n);
#endif
#endif // ARDUINO
}

void MongooseCore::setNameservers(const char *const *servers, size_t count)
{
  Guard guard;
  _nameserverCount = 0;
  for(size_t i = 0; i < count && _nameserverCount < MONGOOSE_NAMESERVERS; i++) {
    // Only a numeric IPv4 server is usable. Anything else -- an IPv6 resolver
    // from DHCPv6/RDNSS ("udp://fe80::1:53" parses to host "fe80"), or a
    // hostname -- would be resolved through the resolver itself, and
    // mg_resolve() -> mg_dnsc_init() -> mg_connect() recurses until the stack
    // overflows. This build's Mongoose has no IPv6 sockets to use one with.
    // mg_aton() also accepts an empty host (the zero address, e.g. from
    // "udp://::1:53") and "localhost", so require a leading digit first.
    struct mg_addr addr;
    struct mg_str host = (nullptr != servers && servers[i]) ? mg_url_host(servers[i]) : mg_str_n(nullptr, 0);
    if(host.len > 0 && host.buf[0] >= '0' && host.buf[0] <= '9' &&
       mg_aton(host, &addr) && !addr.is_ip6) {
      snprintf(_nameserver[_nameserverCount], MONGOOSE_NAMESERVER_LEN, "%s", servers[i]);
      _nameserverCount++;
    }
  }
  _lastFailover = 0;
  useNameserver(0);
}

void MongooseCore::setNameserver(const char *server)
{
  Guard guard;
  setNameservers(&server, 1);
}

void MongooseCore::useNameserver(int index)
{
  _activeNameserver = index;
  if(index >= _nameserverCount) {
    // Nothing configured: keep whatever mgr.dns4.url already holds (the
    // mg_mgr_init() default, or the last server we set). A NULL url would
    // make the next lookup's mg_dnsc_init() call mg_error(0, ...) and crash.
    return;
  }
  // The active URL has its own buffer rather than pointing into the table:
  // setNameservers() rewrites the table in place, so a pointer compare could
  // never see a changed primary.
  if(0 != strcmp(_active, _nameserver[index])) {
    closeResolver();
    snprintf(_active, sizeof(_active), "%s", _nameserver[index]);
  }
  mgr.dns4.url = _active;
}

void MongooseCore::closeResolver()
{
  if(nullptr == mgr.dns4.c) {
    return;
  }

  // mg_dnsc_init() only connects while dns4.c is NULL, so an established
  // resolver socket would keep talking to the old server for ever.
  //
  // Every lookup still in flight was waiting on the server being retired, so
  // all of them should fail now and let their owners retry against the
  // replacement. Do that here, explicitly, rather than leaving it to the old
  // socket's close: dns_cb()'s MG_EV_CLOSE fails *every* entry in the
  // manager-wide active_dns_requests list, and that close is deferred to the
  // next mg_mgr_poll(). A lookup started in between -- by an onError handler
  // reconnecting, say -- goes to the freshly created replacement resolver but
  // joins the same shared list, and would then be failed by the old socket
  // finally closing. Detaching pfn makes that deferred close inert.
  //
  // A lookup that has already failed (the timeout that brought us here) must
  // not be errored twice, hence the is_closing check; cancelling drops its
  // request either way so nothing is left for the list walk to find.
  for(struct mg_connection *c = mgr.conns; c != nullptr; c = c->next) {
    if(c == mgr.dns4.c) {
      continue;
    }
    if(c->is_resolving && !c->is_closing) {
      mg_error(c, "DNS error");
    }
    if(c->is_closing) {
      mg_resolve_cancel(c);
    }
  }

  mgr.dns4.c->pfn = nullptr;
  mgr.dns4.c->is_closing = 1;
  mgr.dns4.c = nullptr;
}

const char *MongooseCore::nameserver() const
{
  Guard guard;
  return mgr.dns4.url;
}

bool MongooseCore::dnsError(const char *error)
{
  Guard guard;
  if(_nameserverCount < 2 || nullptr == error || 0 != strcmp(error, "DNS timeout")) {
    return false;
  }
  uint64_t now = mg_millis();
  if(_lastFailover != 0 && now - _lastFailover < (uint64_t)mgr.dnstimeout) {
    return false;
  }
  _lastFailover = now;
  useNameserver((_activeNameserver + 1) % _nameserverCount);
  DBUGF("DNS timeout, switching nameserver to %s", mgr.dns4.url);
  return true;
}

MongooseCore Mongoose;
