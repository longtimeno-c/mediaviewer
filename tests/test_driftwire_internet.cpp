// Copyright (C) 2026 longtimeno-c
// SPDX-License-Identifier: GPL-3.0-or-later
// Driftwire over the internet with a direct code (issue #472, PR 2): the
// addresses a code carries, the code's text, the router's replies, and the
// mapper against stand-in routers on loopback (PCP, NAT-PMP, UPnP-IGD with
// its IPv6 pinhole). No real router or network is used here.
#include "driftwire_fixture.h"

#include "addons/driftwire/handover.h"
#include "addons/driftwire/host_ports.h"
#include "addons/driftwire/invite.h"
#include "addons/driftwire/mapping.h"

#include <deque>
#include <initializer_list>

#include "addons/driftwire/cli/data_dir.h"
#include "addons/driftwire/cli/host_cmd.h"
#include "addons/driftwire/cli/host_keepers.h"
#include "addons/driftwire/cli/host_setup.h"
#include "wire/serve.h"

namespace mp = mv::driftwire::mapping;
namespace hp = mv::driftwire::host_ports;

namespace {

std::string text_of(const std::string& t) { return t; }

sp::net::address addr(const char* t) {
  auto a = sp::net::parse_address(t);
  REQUIRE(a);
  return *a;
}

std::span<const std::uint8_t> bytes(const std::string& s) {
  return {reinterpret_cast<const std::uint8_t*>(s.data()), s.size()};
}

// A stand-in router: UDP on loopback for PCP / NAT-PMP, answering by `reply`.
struct udp_router {
  std::unique_ptr<sp::net::udp_socket> sock;
  std::atomic<bool> stop{false};
  std::atomic<int> requests{0};
  std::thread t;
  std::function<std::vector<std::uint8_t>(std::span<const std::uint8_t>)> reply;
  explicit udp_router(std::function<std::vector<std::uint8_t>(std::span<const std::uint8_t>)> r) : reply(std::move(r)) {
    auto s = sp::net::open_udp(false, 1, true);
    REQUIRE(s);
    sock = std::move(*s);
    t = std::thread([this] {
      std::uint8_t buf[1100];
      while (!stop.load()) {
        sp::net::endpoint from;
        auto n = sock->receive_from(buf, 50, from);
        if (!n) continue;
        ++requests;
        const auto out = reply({buf, *n});
        if (!out.empty()) (void)sock->send_to(out, from);
      }
    });
  }
  ~udp_router() {
    stop.store(true);
    t.join();
  }
};

std::uint16_t be16(const std::uint8_t* p) { return static_cast<std::uint16_t>(p[0] << 8 | p[1]); }
void put16(std::vector<std::uint8_t>& b, std::uint16_t v) {
  b.push_back(static_cast<std::uint8_t>(v >> 8));
  b.push_back(static_cast<std::uint8_t>(v));
}
void put32(std::vector<std::uint8_t>& b, std::uint32_t v) {
  for (int s = 24; s >= 0; s -= 8) b.push_back(static_cast<std::uint8_t>(v >> s));
}

// PCP (RFC 6887): MAP answered with `outside`, external port `ext` (0: the internal one).
std::vector<std::uint8_t> pcp_answer(std::span<const std::uint8_t> req, const sp::net::address& outside, std::uint16_t ext,
                                     std::uint8_t result = 0) {
  if (req.size() < 60 || req[0] != 2 || req[1] != 1) return {};
  std::vector<std::uint8_t> r = {2, 0x81, 0, result};
  for (int i = 4; i < 8; ++i) r.push_back(req[i]);  // the lifetime asked
  put32(r, 1);                                       // epoch
  r.insert(r.end(), 12, 0);
  r.insert(r.end(), req.begin() + 24, req.begin() + 36);  // nonce
  r.push_back(req[36]);  // the protocol asked
  r.insert(r.end(), 3, 0);
  put16(r, be16(req.data() + 40));
  put16(r, ext ? ext : be16(req.data() + 40));
  r.insert(r.end(), 10, 0);
  r.push_back(0xff);
  r.push_back(0xff);
  r.insert(r.end(), outside.bytes.begin(), outside.bytes.begin() + 4);
  return r;
}

// NAT-PMP (RFC 6886): the outside address, and TCP and UDP maps.
std::vector<std::uint8_t> nat_pmp_answer(std::span<const std::uint8_t> req, const sp::net::address& outside) {
  if (req.size() >= 2 && req[0] != 0) return {0, static_cast<std::uint8_t>(128 + req[1]), 0, 1};  // a PCP ask: version 0 says no
  if (req.size() == 2 && req[1] == 0) {
    std::vector<std::uint8_t> r = {0, 128, 0, 0};
    put32(r, 7);
    r.insert(r.end(), outside.bytes.begin(), outside.bytes.begin() + 4);
    return r;
  }
  if (req.size() == 12 && (req[1] == 1 || req[1] == 2)) {
    std::vector<std::uint8_t> r = {0, static_cast<std::uint8_t>(128 + req[1]), 0, 0};
    put32(r, 7);
    put16(r, be16(req.data() + 4));
    put16(r, be16(req.data() + 4) == 0 ? 0 : 40001);
    r.insert(r.end(), req.begin() + 8, req.begin() + 12);
    return r;
  }
  return {};
}

// A stand-in UPnP gateway: SSDP on a loopback UDP port, HTTP on a loopback
// TCP port (the description and SOAP).
struct upnp_router {
  std::unique_ptr<sp::net::udp_socket> ssdp;
  std::unique_ptr<sp::net::listener> http;
  std::atomic<bool> stop{false};
  std::thread ssdp_thread, http_thread;
  std::mutex m;
  std::vector<std::string> actions;  // SOAPAction values seen, then " TCP" or " UDP" when a request names one
  std::atomic<int> requests{0};      // every HTTP request, the description's too
  std::string outside = "81.2.69.160";
  std::string wan_service;           // the description's WAN service type ("": the usual)
  std::string existing_443;          // a forward of 443 already there, to this client ("": none)
  bool igd2 = true;
  bool chunked = false;
  upnp_router() {
    auto s = sp::net::open_udp(false, 1, true);
    REQUIRE(s);
    ssdp = std::move(*s);
    auto h = sp::net::listen(true);
    REQUIRE(h);
    http = std::move(*h);
    ssdp_thread = std::thread([this] {
      std::uint8_t buf[2048];
      while (!stop.load()) {
        sp::net::endpoint from;
        auto n = ssdp->receive_from(buf, 50, from);
        if (!n) continue;
        const std::string reply = "HTTP/1.1 200 OK\r\nCACHE-CONTROL: max-age=120\r\nST: x\r\nLocation: http://127.0.0.1:" +
                                  std::to_string(http->port()) + "/rootDesc.xml\r\n\r\n";
        (void)ssdp->send_to(bytes(reply), from);
      }
    });
    http_thread = std::thread([this] {
      while (!stop.load()) {
        auto c = http->accept(100);
        if (!c) continue;
        serve(**c);
      }
    });
  }
  ~upnp_router() {
    stop.store(true);
    http->shutdown();
    ssdp_thread.join();
    http_thread.join();
  }
  void serve(sp::link& l) {
    ++requests;
    std::string req;
    std::uint8_t buf[4096];
    // The headers, then Content-Length of body.
    for (;;) {
      auto n = l.read_some(buf, 2000);
      if (!n || *n == 0) return;
      req.append(reinterpret_cast<const char*>(buf), *n);
      const auto end = req.find("\r\n\r\n");
      if (end == std::string::npos) continue;
      const auto cl = req.find("Content-Length: ");
      const std::size_t want = cl == std::string::npos ? 0 : std::stoul(req.substr(cl + 16));
      if (req.size() >= end + 4 + want) break;
    }
    std::string body;
    if (req.rfind("GET /rootDesc.xml", 0) == 0) {
      body = std::string("<?xml version=\"1.0\"?><root><device><deviceList><device><serviceList>") +
             "<service><serviceType>" +
             (wan_service.empty() ? std::string("urn:schemas-upnp-org:service:WANIPConnection:") + (igd2 ? "2" : "1")
                                  : wan_service) +
             "</serviceType><controlURL>/ctl/IPConn</controlURL></service>" +
             (igd2 ? "<service><serviceType>urn:schemas-upnp-org:service:WANIPv6FirewallControl:1</serviceType>"
                     "<controlURL>ctl/IP6FCtl</controlURL></service>"
                   : "") +
             "</serviceList></device></deviceList></device></root>";
    } else {
      const auto a = req.find("SOAPAction: \"");
      const std::string action = a == std::string::npos ? "" : req.substr(a + 13, req.find('"', a + 13) - a - 13);
      std::string named;
      if (const auto p = req.find("<NewProtocol>"); p != std::string::npos) named = " " + req.substr(p + 13, 3);
      if (const auto p = req.find("<Protocol>"); p != std::string::npos) {
        named = req.compare(p + 10, 3, "17<") == 0 ? " UDP" : " TCP";
      }
      {
        std::lock_guard lock(m);
        actions.push_back(action + named);
      }
      const std::string op = action.substr(action.find('#') + 1);
      body = "<?xml version=\"1.0\"?><s:Envelope><s:Body><u:" + op + "Response>";
      if (op == "GetExternalIPAddress") body += "<NewExternalIPAddress>" + outside + "</NewExternalIPAddress>";
      if (op == "AddPinhole") body += "<UniqueID>42</UniqueID>";
      if (op == "GetSpecificPortMappingEntry") {
        if (existing_443.empty() || req.find("<NewExternalPort>443<") == std::string::npos) {
          // UPnP's "no such entry" (714).
          const std::string fault = "<s:Envelope><s:Body><s:Fault><detail><UPnPError><errorCode>714</errorCode>"
                                    "</UPnPError></detail></s:Fault></s:Body></s:Envelope>";
          (void)l.write_all(bytes("HTTP/1.1 500 Internal Server Error\r\nContent-Length: " +
                                  std::to_string(fault.size()) + "\r\n\r\n" + fault));
          l.shutdown();
          return;
        }
        body += "<NewInternalPort>443</NewInternalPort><NewInternalClient>" + existing_443 +
                "</NewInternalClient><NewPortMappingDescription>web</NewPortMappingDescription>";
      }
      body += "</u:" + op + "Response></s:Body></s:Envelope>";
    }
    std::string out = "HTTP/1.1 200 OK\r\nContent-Type: text/xml\r\n";
    if (chunked) {
      out += "Transfer-Encoding: chunked\r\n\r\n";
      const std::size_t half = body.size() / 2;
      char line[24];  // any size_t in hex, CRLF
      std::snprintf(line, sizeof line, "%zx\r\n", half);
      out += line + body.substr(0, half) + "\r\n";
      std::snprintf(line, sizeof line, "%zx\r\n", body.size() - half);
      out += line + body.substr(half) + "\r\n0\r\n\r\n";
    } else {
      out += "Content-Length: " + std::to_string(body.size()) + "\r\n\r\n" + body;
    }
    (void)l.write_all(bytes(out));
    l.shutdown();
  }
  std::vector<std::string> seen() {
    std::lock_guard lock(m);
    return actions;
  }
};

mp::options on_loopback(std::uint16_t gateway_port, std::uint16_t ssdp_port = 9) {
  mp::options o;
  o.gateway = addr("127.0.0.1");
  o.gateway_port = gateway_port;
  o.ssdp = {"127.0.0.1", ssdp_port};
  o.timeout_ms = 800;
  return o;
}

}  // namespace

// ---- addresses ---------------------------------------------------------------------------------

TEST_CASE("driftwire internet: addresses parse and print as RFC 5952 says", "[driftwire]") {
  struct row {
    const char* in;
    const char* out;
  };
  for (const row r : {row{"192.0.2.1", "192.0.2.1"}, row{"::", "::"}, row{"::1", "::1"},
                      row{"2001:DB8:0:0:8:800:200C:417A", "2001:db8::8:800:200c:417a"},
                      row{"2001:db8:0:0:1:0:0:1", "2001:db8::1:0:0:1"}, row{"2001:0db8::0001", "2001:db8::1"},
                      row{"1:0:0:2:0:0:0:3", "1:0:0:2::3"}, row{"::ffff:192.0.2.128", "::ffff:c000:280"},
                      row{"fe80::1", "fe80::1"}, row{"1::", "1::"}, row{"1:2:3:4:5:6:7::", "1:2:3:4:5:6:7:0"}}) {
    INFO(r.in);
    const auto a = sp::net::parse_address(r.in);
    REQUIRE(a);
    CHECK(sp::net::address_text(*a) == r.out);
    CHECK(sp::net::parse_address(sp::net::address_text(*a)) == a);
  }
  for (const char* bad : {"", "1.2.3", "1.2.3.4.5", "256.1.1.1", "01.2.3.4", "1::2::3", ":1", "1:", "1:::2", "g::1",
                          "12345::1", "1:2:3:4:5:6:7:8:9", "::1.2.3", "1.2.3.4:80", "[::1]"}) {
    INFO(bad);
    CHECK_FALSE(sp::net::parse_address(bad));
  }
}

TEST_CASE("driftwire internet: only addresses the internet can reach count as public", "[driftwire]") {
  for (const char* yes : {"81.2.69.160", "8.8.8.8", "2a00:1450:4009:81f::200e", "2606:4700::1111"}) {
    INFO(yes);
    CHECK(sp::net::is_public(addr(yes)));
  }
  for (const char* no : {"10.1.2.3", "172.16.0.1", "172.31.255.255", "192.168.1.1", "100.64.0.1", "100.127.255.1",
                         "127.0.0.1", "169.254.1.1", "0.0.0.0", "224.0.0.1", "255.255.255.255", "192.0.2.1",
                         "198.51.100.1", "203.0.113.1", "198.18.0.1", "::1", "::", "fe80::1", "fd00::1", "fc12::1",
                         "ff02::1", "2001:db8::1", "2002:c000:0204::1", "::ffff:8.8.8.8"}) {
    INFO(no);
    CHECK_FALSE(sp::net::is_public(addr(no)));
  }
}

// ---- the code ----------------------------------------------------------------------------------

TEST_CASE("driftwire internet: a code carries its secret and places, and a typo is caught", "[driftwire]") {
  const std::vector<sp::net::endpoint> places = {{"81.2.69.160", 41000}, {"2a00:1450:4009:81f::200e", 443},
                                                 {"192.168.1.20", 41000}};
  const auto c = sp::invite::make(places);
  REQUIRE(c.places.size() == 3);
  const std::string text = sp::invite::encode(c);
  INFO(text);
  CHECK(text.size() <= 90);  // three places, one IPv6: the longest a code usually gets
  auto back = sp::invite::decode(text);
  REQUIRE(back);
  CHECK(back->secret == c.secret);
  REQUIRE(back->places.size() == 3);
  CHECK(back->places[1].address == "2a00:1450:4009:81f::200e");
  CHECK(back->places[1].port == 443);
  // Pasted lower-case, without the dashes, with O for 0: the same code.
  std::string loose;
  for (char ch : text) {
    if (ch == '-') continue;
    loose.push_back(ch == '0' ? 'o' : static_cast<char>(std::tolower(static_cast<unsigned char>(ch))));
  }
  CHECK(sp::invite::decode(loose));
  // The link form.
  const std::string link = sp::invite::link(c);
  CHECK(link.rfind(sp::invite::kLinkPrefix, 0) == 0);
  auto from_link = sp::invite::decode(link);
  REQUIRE(from_link);
  CHECK(from_link->secret == c.secret);
  // A mistyped character is caught here, not spent on the receiver.
  int caught = 0, tries = 0;
  for (std::size_t i = 0; i < text.size(); ++i) {
    if (text[i] == '-') continue;
    std::string typo = text;
    typo[i] = text[i] == 'Z' ? 'Y' : 'Z';
    ++tries;
    caught += sp::invite::decode(typo) ? 0 : 1;
  }
  CHECK(caught >= tries - 1);  // a two-byte check: one in 65 536 slips through
  // An IPv4-only code is short enough to read out.
  const auto small = sp::invite::make({{"81.2.69.160", 41000}});
  CHECK(sp::invite::encode(small).size() <= 32);
  CHECK(text_of(sp::invite::encode(small)).find('-') == 4);
  for (const char* junk : {"", "ABCD", "not a code at all", "mediaviewer://driftwire?code="}) CHECK_FALSE(sp::invite::decode(junk));
}

// ---- the router's replies ------------------------------------------------------------------------

TEST_CASE("driftwire internet: UPnP's answers are read, and only a local gateway is followed", "[driftwire]") {
  const auto gw = addr("192.168.1.1");
  CHECK(mp::parse_ssdp_location("HTTP/1.1 200 OK\r\nLOCATION: http://192.168.1.1:5000/rootDesc.xml\r\n\r\n", gw) ==
        "http://192.168.1.1:5000/rootDesc.xml");
  // A public or named host is not the router on this network: not followed.
  CHECK_FALSE(mp::parse_ssdp_location("HTTP/1.1 200 OK\r\nLOCATION: http://81.2.69.160/x.xml\r\n\r\n", gw));
  CHECK_FALSE(mp::parse_ssdp_location("HTTP/1.1 200 OK\r\nLOCATION: http://router.example/x.xml\r\n\r\n", gw));
  CHECK_FALSE(mp::parse_ssdp_location("HTTP/1.1 200 OK\r\nLOCATION: https://192.168.1.1/x.xml\r\n\r\n", gw));
  const std::string xml =
      "<root><URLBase>http://192.168.1.1:5000/</URLBase><service><serviceType>urn:schemas-upnp-org:service:"
      "WANPPPConnection:1</serviceType><controlURL>ctl/PPP</controlURL></service><service><serviceType>urn:"
      "schemas-upnp-org:service:WANIPConnection:2</serviceType><controlURL>/ctl/IP</controlURL></service></root>";
  const auto d = mp::parse_description(xml, "http://192.168.1.1:5000/rootDesc.xml", gw);
  REQUIRE(d);
  CHECK(d->service == "urn:schemas-upnp-org:service:WANIPConnection:2");
  CHECK(d->control == "http://192.168.1.1:5000/ctl/IP");
  const auto chunked = mp::parse_http("HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n4\r\nWiki\r\n5\r\npedia\r\n0\r\n\r\n");
  REQUIRE(chunked);
  CHECK(chunked->status == 200);
  CHECK(chunked->body == "Wikipedia");
  CHECK(mp::xml_value("<a:B x=\"1\"> v </a:B>", "B") == "v");
  CHECK_FALSE(mp::parse_http("garbage"));
}

TEST_CASE("driftwire internet: a hostile SSDP answer or device description is refused (#499)", "[driftwire]") {
  const auto gw = addr("192.168.1.1");
  auto ssdp = [&](const std::string& location) {
    return mp::parse_ssdp_location("HTTP/1.1 200 OK\r\nLOCATION: " + location + "\r\n\r\n", gw);
  };
  // Another host on the network, this machine, 0/8, link-local, multicast:
  // only the gateway itself is followed.
  for (const char* bad : {"http://192.168.1.77:5000/d.xml", "http://127.0.0.1:631/", "http://0.0.0.0:80/",
                          "http://169.254.1.1/x", "http://224.0.0.1/x", "http://255.255.255.255/x",
                          "http://192.168.1.1:5000/a b", "http://192.168.1.1:0/"}) {
    INFO(bad);
    CHECK_FALSE(ssdp(bad));
  }
  // Even with no gateway to compare with (never so in the mapper), loopback
  // and the rest are not a router.
  for (const char* bad : {"127.0.0.1", "0.0.0.0", "169.254.0.1", "239.255.255.250"}) {
    INFO(bad);
    CHECK_FALSE(mp::parse_ssdp_location("HTTP/1.1 200 OK\r\nLOCATION: http://" + std::string(bad) + "/\r\n\r\n", addr("192.168.1.1")));
  }
  CHECK(mp::service_type("urn:schemas-upnp-org:service:WANIPConnection:2"));
  for (const char* bad : {"", "urn:", "urn:x\r\nHost: evil", "urn:x\"y", "urn:x y", "urn:x#y", "http:x", "urn:x\n"}) {
    INFO(bad);
    CHECK_FALSE(mp::service_type(bad));
  }
  auto described = [&](const std::string& base, const std::string& type, const std::string& control) {
    const std::string xml = "<root>" + (base.empty() ? "" : "<URLBase>" + base + "</URLBase>") +
                            "<service><serviceType>" + type + "</serviceType><controlURL>" + control +
                            "</controlURL></service></root>";
    return mp::parse_description(xml, "http://192.168.1.1:5000/rootDesc.xml", gw);
  };
  const std::string wan = "urn:schemas-upnp-org:service:WANIPConnection:1";
  // A CR/LF in the service type was a second HTTP request to the control URL.
  CHECK_FALSE(described("", wan + "#x\"\r\n\r\nPOST /evil HTTP/1.1\r\nX: \"", "/ctl"));
  CHECK_FALSE(described("", "urn:schemas-upnp-org:service:WANIPConnection:1 x", "/ctl"));
  // A control URL anywhere but the gateway.
  for (const char* bad : {"http://127.0.0.1:8080/", "http://0.0.0.0/c", "http://169.254.169.254/latest", "http://192.168.1.2/c",
                          "http://81.2.69.160/c"}) {
    INFO(bad);
    CHECK_FALSE(described("", wan, bad));
  }
  // A URLBase elsewhere is not used: relative URLs stay at the gateway.
  const auto d = described("http://127.0.0.1:631/", wan, "/ctl");
  REQUIRE(d);
  CHECK(d->control == "http://192.168.1.1:5000/ctl");
  // A location not at the gateway.
  CHECK_FALSE(mp::parse_description("<root/>", "http://192.168.1.9:5000/d.xml", gw));
}

// ---- the mapper, against stand-in routers -----------------------------------------------------------

TEST_CASE("driftwire internet: PCP maps a port and removes it", "[driftwire]") {
  const auto outside = addr("81.2.69.160");
  std::atomic<int> deletes{0};
  udp_router router([&](std::span<const std::uint8_t> req) {
    if (req.size() >= 8 && req[4] == 0 && req[5] == 0 && req[6] == 0 && req[7] == 0) ++deletes;
    return pcp_answer(req, outside, 443);
  });
  mp::mapper m(on_loopback(router.sock->port()));
  auto got = m.map_tcp(41000, 443, 3600);
  REQUIRE(got);
  CHECK(got->how == mp::method::pcp);
  CHECK(got->external.address == "81.2.69.160");
  CHECK(got->external.port == 443);
  m.remove(*got);
  CHECK(deletes.load() == 1);
}

TEST_CASE("driftwire internet: a NAT-PMP router answers when PCP is not spoken", "[driftwire]") {
  const auto outside = addr("81.2.69.160");
  udp_router router([&](std::span<const std::uint8_t> req) { return nat_pmp_answer(req, outside); });
  mp::mapper m(on_loopback(router.sock->port()));
  auto got = m.map_tcp(41000, 0, 3600);
  REQUIRE(got);
  CHECK(got->how == mp::method::nat_pmp);
  CHECK(got->external.address == "81.2.69.160");
  CHECK(got->external.port == 40001);
  REQUIRE(m.notes().size() >= 2);
  CHECK(m.notes()[0] == "PCP: no answer");
}

TEST_CASE("driftwire internet: a router behind another NAT is reported, not used", "[driftwire]") {
  const auto cgnat = addr("100.64.12.34");
  udp_router router([&](std::span<const std::uint8_t> req) { return pcp_answer(req, cgnat, 0); });
  mp::mapper m(on_loopback(router.sock->port()));
  CHECK_FALSE(m.map_tcp(41000, 0, 3600));
  CHECK(m.behind_another_nat());
}

TEST_CASE("driftwire internet: UPnP-IGD maps a port, opens an IPv6 pinhole, and removes both", "[driftwire]") {
  for (const bool chunked : {false, true}) {
    upnp_router upnp;
    upnp.chunked = chunked;
    // No PCP / NAT-PMP answer (a port nobody listens on): UPnP is asked.
    auto quiet = sp::net::open_udp(false, 1, true);
    REQUIRE(quiet);
    mp::mapper m(on_loopback((*quiet)->port(), upnp.ssdp->port()));
    auto got = m.map_tcp(41000, 0, 3600);
    INFO("chunked " << chunked);
    REQUIRE(got);
    CHECK(got->how == mp::method::upnp);
    CHECK(got->external.address == "81.2.69.160");
    CHECK(got->external.port == 41000);
    auto hole = m.pinhole_v6(addr("2a00:1450:4009:81f::200e"), 41000, 3600);
    REQUIRE(hole);
    CHECK(hole->pinhole_id == "42");
    m.remove(*got);
    m.remove(*hole);
    const auto seen = upnp.seen();
    auto has = [&](const char* op) {
      return std::any_of(seen.begin(), seen.end(), [&](const std::string& s) { return s.find(op) != std::string::npos; });
    };
    CHECK(has("#GetExternalIPAddress"));
    CHECK(has("#AddPortMapping"));
    CHECK(has("WANIPv6FirewallControl:1#AddPinhole"));
    CHECK(has("#DeletePortMapping"));
    CHECK(has("#DeletePinhole"));
  }
}

TEST_CASE("driftwire internet: UPnP follows only the gateway's SSDP answer, and refuses a smuggling service type", "[driftwire]") {
  {
    // The stand-in answers SSDP from 127.0.0.1; the gateway is elsewhere
    // (another device answering on the network): not followed.
    upnp_router upnp;
    auto quiet = sp::net::open_udp(false, 1, true);
    REQUIRE(quiet);
    auto o = on_loopback((*quiet)->port(), upnp.ssdp->port());
    o.gateway = addr("127.0.0.2");
    o.timeout_ms = 400;
    mp::mapper m(o);
    CHECK_FALSE(m.map_tcp(41000, 0, 120));
    CHECK(std::find(m.notes().begin(), m.notes().end(), "UPnP: no gateway answered") != m.notes().end());
    CHECK(upnp.requests.load() == 0);  // not even its description was fetched
  }
  {
    upnp_router upnp;
    upnp.wan_service = "urn:schemas-upnp-org:service:WANIPConnection:1#X\"\r\nContent-Length: 0\r\n\r\nPOST /x HTTP/1.1\r\nA: \"";
    auto quiet = sp::net::open_udp(false, 1, true);
    REQUIRE(quiet);
    mp::mapper m(on_loopback((*quiet)->port(), upnp.ssdp->port()));
    CHECK_FALSE(m.map_tcp(41000, 0, 120));
    CHECK(upnp.seen().empty());  // no SOAP request at all
  }
}

TEST_CASE("driftwire internet: a port someone else forwards is not taken over", "[driftwire]") {
  upnp_router upnp;
  upnp.igd2 = false;
  upnp.existing_443 = "192.168.1.50";  // the person's own forward
  auto quiet = sp::net::open_udp(false, 1, true);
  REQUIRE(quiet);
  mp::mapper m(on_loopback((*quiet)->port(), upnp.ssdp->port()));
  CHECK_FALSE(m.map_tcp(41000, 443, 120));
  const auto seen = upnp.seen();
  CHECK(std::none_of(seen.begin(), seen.end(), [](const std::string& s) { return s.find("#AddPortMapping") != std::string::npos; }));
}

TEST_CASE("driftwire internet: mappings are renewed while held and removed after (#499)", "[driftwire]") {
  const auto outside = addr("81.2.69.160");
  std::atomic<int> maps{0}, deletes{0};
  udp_router router([&](std::span<const std::uint8_t> req) {
    if (req.size() >= 8 && req[4] == 0 && req[5] == 0 && req[6] == 0 && req[7] == 0) {
      ++deletes;
    } else {
      ++maps;
    }
    return pcp_answer(req, outside, 41000);
  });
  auto mapper = std::make_unique<mp::mapper>(on_loopback(router.sock->port()));
  auto got = mapper->map_tcp(41000, 0, 2);
  REQUIRE(got);
  CHECK(maps.load() == 1);
  {
    mp::keeper k(std::move(mapper), {*got}, 2);  // renewed every second
    std::this_thread::sleep_for(std::chrono::milliseconds(2600));
    CHECK(maps.load() >= 3);
    CHECK(deletes.load() == 0);
  }
  CHECK(deletes.load() == 1);
}

// ---- the internet handshake ------------------------------------------------------------------------

namespace {
struct internet_pair {
  mv::result<std::unique_ptr<sp::channel>> sender = mv::err(mv::status::internal);
  mv::result<std::unique_ptr<sp::channel>> receiver = mv::err(mv::status::internal);
};
internet_pair open_internet(const std::array<std::uint8_t, 6>& typed, std::optional<std::array<std::uint8_t, 6>> shown) {
  auto [a, b] = loopback_pair();
  internet_pair p;
  std::thread t([&, l = std::shared_ptr<sp::link>(std::move(b))]() mutable {
    auto h = sp::channel::read_hello(*l, std::chrono::steady_clock::now() + std::chrono::seconds(5));
    if (!h) {
      p.receiver = mv::err(h.error());
      return;
    }
    sp::channel::options o;
    if (shown) o.internet_secret = std::vector<std::uint8_t>(shown->begin(), shown->end());
    p.receiver = sp::channel::open_server(l, std::move(*h), "bbbbbbbbbbbbbbbb", "Bea", o);
  });
  p.sender = sp::channel::open_internet(std::shared_ptr<sp::link>(std::move(a)), typed, "aaaaaaaaaaaaaaaa", "Ann");
  t.join();
  return p;
}
}  // namespace

TEST_CASE("driftwire internet: PCP and NAT-PMP map UDP with UDP's protocol, and a UDP answer is not taken for TCP",
          "[driftwire]") {
  const auto outside = addr("81.2.69.160");
  {
    std::mutex m;
    std::vector<std::uint8_t> protocols;  // what each PCP request asked for
    udp_router router([&](std::span<const std::uint8_t> req) {
      if (req.size() >= 60) {
        std::lock_guard lock(m);
        protocols.push_back(req[36]);
      }
      return pcp_answer(req, outside, 0);
    });
    mp::mapper mapper(on_loopback(router.sock->port()));
    auto got = mapper.map_udp(41000, 41000, 3600);
    REQUIRE(got);
    CHECK(got->udp);
    CHECK(got->how == mp::method::pcp);
    CHECK(got->external.port == 41000);
    CHECK(mapper.renew(*got, 3600));
    mapper.remove(*got);
    std::lock_guard lock(m);
    CHECK(protocols == std::vector<std::uint8_t>{17, 17, 17});  // map, renew, remove: all UDP
  }
  {
    std::mutex m;
    std::vector<std::uint8_t> ops;  // NAT-PMP opcodes of the map requests
    udp_router router([&](std::span<const std::uint8_t> req) {
      if (req.size() == 12) {
        std::lock_guard lock(m);
        ops.push_back(req[1]);
      }
      return nat_pmp_answer(req, outside);
    });
    mp::mapper mapper(on_loopback(router.sock->port()));
    auto got = mapper.map_udp(41000, 0, 3600);
    REQUIRE(got);
    CHECK(got->udp);
    CHECK(got->how == mp::method::nat_pmp);
    mapper.remove(*got);
    std::lock_guard lock(m);
    CHECK(ops == std::vector<std::uint8_t>{1, 1});  // RFC 6886: 1 is UDP
  }
  // A reply for the other protocol is not this request's answer.
  std::array<std::uint8_t, 12> nonce{};
  std::vector<std::uint8_t> ask(60, 0);
  ask[0] = 2;
  ask[1] = 1;
  ask[36] = 17;
  const auto udp_reply = pcp_answer(ask, outside, 0);
  CHECK(mp::parse_pcp_map(udp_reply, nonce, true));
  CHECK_FALSE(mp::parse_pcp_map(udp_reply, nonce));
  const std::uint8_t pmp_udp[16] = {0, 129, 0, 0, 0, 0, 0, 7, 0xa0, 0x28, 0xa0, 0x28, 0, 0, 0x0e, 0x10};
  CHECK(mp::parse_nat_pmp_map(pmp_udp, true));
  CHECK_FALSE(mp::parse_nat_pmp_map(pmp_udp));
}

TEST_CASE("driftwire internet: UPnP-IGD maps UDP, opens a UDP pinhole, and removes both as UDP", "[driftwire]") {
  upnp_router upnp;
  auto quiet = sp::net::open_udp(false, 1, true);
  REQUIRE(quiet);
  mp::mapper m(on_loopback((*quiet)->port(), upnp.ssdp->port()));
  auto got = m.map_udp(41000, 41000, 3600);
  REQUIRE(got);
  CHECK(got->udp);
  CHECK(got->how == mp::method::upnp);
  auto hole = m.pinhole_v6(addr("2a00:1450:4009:81f::200e"), 41000, 3600, true);
  REQUIRE(hole);
  CHECK(m.renew(*got, 3600));
  m.remove(*got);
  m.remove(*hole);
  const auto seen = upnp.seen();
  auto has = [&](const char* op) { return std::find(seen.begin(), seen.end(), op) != seen.end(); };
  CHECK(has("urn:schemas-upnp-org:service:WANIPConnection:2#GetSpecificPortMappingEntry UDP"));
  CHECK(has("urn:schemas-upnp-org:service:WANIPConnection:2#AddPortMapping UDP"));
  CHECK(has("urn:schemas-upnp-org:service:WANIPv6FirewallControl:1#AddPinhole UDP"));
  CHECK(has("urn:schemas-upnp-org:service:WANIPConnection:2#DeletePortMapping UDP"));
  CHECK(std::none_of(seen.begin(), seen.end(), [](const std::string& s) { return s.ends_with(" TCP"); }));
}

TEST_CASE("driftwire internet: the ledger keeps a UDP mapping as UDP, and an older ledger's lines are TCP",
          "[driftwire]") {
  mp::mapped tcp, udp;
  tcp.how = udp.how = mp::method::pcp;
  tcp.internal_port = udp.internal_port = 7878;
  tcp.external = udp.external = {"81.2.69.160", 7878};
  udp.udp = true;
  const auto text = mp::ledger_text(addr("192.168.1.1"), {tcp, udp});
  const auto back = mp::parse_ledger(text);
  REQUIRE(back);
  REQUIRE(back->second.size() == 2);
  CHECK_FALSE(back->second[0].udp);
  CHECK(back->second[1].udp);
  CHECK(text.find("\nm ") != std::string::npos);  // the TCP line as an older app wrote it
  CHECK(text.find("\nu ") != std::string::npos);
}

TEST_CASE("driftwire internet: the right code opens both ends, with the same check", "[driftwire]") {
  const std::array<std::uint8_t, 6> secret = {1, 2, 3, 4, 5, 6};
  auto p = open_internet(secret, secret);
  REQUIRE(p.sender);
  REQUIRE(p.receiver);
  CHECK((*p.sender)->internet());
  CHECK((*p.receiver)->internet());
  CHECK((*p.sender)->code() == (*p.receiver)->code());
  CHECK((*p.sender)->code().size() == 7);
  CHECK((*p.sender)->resumable());
  CHECK((*p.receiver)->peer_name() == "Ann");
  REQUIRE((*p.sender)->send(sp::msg::offer, std::string_view("{\"n\":1}")));
  sp::message m;
  REQUIRE((*p.receiver)->receive(m, 3000));
  CHECK(m.text() == "{\"n\":1}");
}

TEST_CASE("driftwire internet: a wrong code is refused at the receiver's first read", "[driftwire]") {
  const std::array<std::uint8_t, 6> shown = {1, 2, 3, 4, 5, 6};
  std::array<std::uint8_t, 6> typed = shown;
  typed[5] ^= 1;
  auto p = open_internet(typed, shown);
  REQUIRE_FALSE(p.receiver);
  CHECK(p.receiver.error() == mv::status::permission_denied);
  REQUIRE_FALSE(p.sender);
  // And with no code waiting, an internet hello is simply closed.
  auto q = open_internet(shown, std::nullopt);
  REQUIRE_FALSE(q.receiver);
  CHECK(q.receiver.error() == mv::status::not_found);
  REQUIRE_FALSE(q.sender);
}

// ---- two engines over a code ----------------------------------------------------------------------

namespace {

// One MediaViewer on "the internet": no LAN beacon heard, no Bluetooth; its
// codes point at its loopback addresses and no router is asked.
struct far_client {
  fake_host host;
  sp::engine eng;
  far_client(const fs::path& received, const std::string& name, int code_ms = sp::kCodeLifetimeMs)
      : host(received), eng(host, options(name, code_ms)) {
    eng.screen_opened("");
    eng.on_event("internet", 2, "true");
  }
  static sp::engine::options options(const std::string& name, int code_ms) {
    sp::engine::options o;
    o.my_name = name;
    o.use_bluetooth = false;
    o.loopback_only = true;
    o.make_discovery = [] { return std::make_unique<inject_discovery>(); };
    o.internet_loopback = true;
    o.internet_mapping = std::nullopt;
    o.code_lifetime_ms = code_ms;
    return o;
  }
  std::string make_code() {
    eng.on_event("make_code", 1, "");
    std::string code;
    REQUIRE(eventually([&] {
      const auto v = eng.snapshot();
      code = v.code_text;
      return v.code_phase == static_cast<std::uint8_t>(sp::internet_receiver::phase::ready) && !code.empty();
    }));
    return code;
  }
  void send_to(const std::string& code) {
    eng.on_event("send_code", 2, "\"" + code + "\"");
    eng.on_event("send_to_code", 1, "");
  }
  void pick(const std::vector<fs::path>& files) {
    std::vector<std::string> paths;
    for (const auto& f : files) paths.push_back(utf8(f));
    eng.set_files(paths);
    REQUIRE(eventually([&] {
      const auto v = eng.snapshot();
      return !v.reading_folder && v.file_count >= files.size();
    }));
  }
};

}  // namespace

TEST_CASE("driftwire internet: a code sends files, with the name confirmed and the same check on both screens",
          "[driftwire]") {
  scratch_dir s("driftwire_code_send");
  far_client bea(s / "bea_received", "Bea");
  far_client ann(s / "ann_received", "Ann");
  const fs::path f = s / "out" / "clip.mov";
  write_bytes(f, pattern(3 * 1024 * 1024 + 17, 9));
  ann.pick({f});
  const std::string code = bea.make_code();
  ann.send_to(code);
  REQUIRE(eventually([&] { return ann.eng.snapshot().out == sp::view::out_phase::naming; }));
  REQUIRE(eventually([&] { return bea.eng.snapshot().in == sp::view::in_phase::connecting; }));
  const auto a = ann.eng.snapshot();
  const auto b = bea.eng.snapshot();
  CHECK(a.out_peer == "Bea");
  CHECK(b.in_peer == "Ann");
  CHECK(b.in_internet);
  CHECK(a.out_check == b.in_code);  // the check, the same on both screens
  CHECK(a.out_via == "the internet");
  // The code is spent the moment it is tried.
  CHECK(b.code_phase == static_cast<std::uint8_t>(sp::internet_receiver::phase::used));
  ann.eng.on_event("out_confirm", 1, "");
  REQUIRE(eventually([&] { return bea.eng.snapshot().in == sp::view::in_phase::asking; }));
  bea.eng.on_event("accept", 1, "");
  ann.eng.wait_idle();
  bea.eng.wait_idle();
  INFO(ann.eng.snapshot().out_note);
  CHECK(ann.eng.snapshot().out == sp::view::out_phase::done);
  CHECK(read_bytes(s / "bea_received" / "clip.mov") == read_bytes(f));
  CHECK_FALSE(any_temporary(s / "bea_received"));

  // The same code again: it worked once, so it does not work now.
  far_client cy(s / "cy_received", "Cy");
  cy.pick({f});
  cy.send_to(code);
  REQUIRE(eventually([&] { return cy.eng.snapshot().out == sp::view::out_phase::ended ||
                                  cy.eng.snapshot().out_attempt >= 2; }, 20));
  cy.eng.on_event("out_cancel", 1, "");
  cy.eng.wait_idle();
  CHECK(cy.eng.snapshot().out == sp::view::out_phase::ended);
  CHECK(bea.eng.snapshot().in != sp::view::in_phase::asking);
}

// A host asks for a code until its view shows one, and its view lags the
// engine's: asked again while the code is being made or waits, the code
// stays. A second one replaced the first after its text was shown, and on
// Windows took the first one's freed port, so the sender typing the first
// code reached the second's listener ("The code did not work").
TEST_CASE("driftwire internet: asking again for a code while one is made or waits keeps it", "[driftwire]") {
  scratch_dir s("driftwire_code_asked_again");
  far_client bea(s / "bea_received", "Bea");
  using phase = sp::internet_receiver::phase;
  // Asked every few milliseconds until it is ready, as a host might.
  std::string code;
  REQUIRE(eventually([&] {
    bea.eng.on_event("make_code", 1, "");
    const auto v = bea.eng.snapshot();
    code = v.code_text;
    return v.code_phase == static_cast<std::uint8_t>(phase::ready) && !code.empty();
  }));
  // ... and while it waits.
  for (int i = 0; i < 10; ++i) {
    bea.eng.on_event("make_code", 1, "");
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
  }
  std::this_thread::sleep_for(std::chrono::milliseconds(500));
  const auto v = bea.eng.snapshot();
  CHECK(v.code_phase == static_cast<std::uint8_t>(phase::ready));
  CHECK(v.code_text == code);
}

// #496: a code's listener stays up while the transfer it carries runs (the
// way its rejoins come back). Whoever finds its port then (the code was seen,
// or the port scanned) and says a nearby hello gets nothing: no handshake, so
// no static key, id or name, and not even "busy".
TEST_CASE("driftwire internet: a spent code's listener says nothing to a nearby hello while its transfer runs (#496)",
          "[driftwire]") {
  scratch_dir s("driftwire_code_listener_strangers");
  far_client bea(s / "bea_received", "Bea");
  far_client ann(s / "ann_received", "Ann");
  const fs::path f = s / "out" / "clip.mov";
  write_bytes(f, pattern(1024 * 1024 + 5, 4));
  ann.pick({f});
  const std::string code = bea.make_code();
  const auto c = sp::invite::decode(code);
  REQUIRE(c);
  REQUIRE_FALSE(c->places.empty());
  ann.send_to(code);
  REQUIRE(eventually([&] { return ann.eng.snapshot().out == sp::view::out_phase::naming; }));
  ann.eng.on_event("out_confirm", 1, "");
  REQUIRE(eventually([&] { return bea.eng.snapshot().in == sp::view::in_phase::asking; }));
  int reached = 0;
  for (const auto& at : c->places) {
    for (const std::uint32_t v : {sp::kProtocol1, sp::kProtocol2, sp::kProtocolVersion}) {
      INFO("protocol " << v << " at " << at.address);
      const auto r = probe_nearby(at, v);
      if (!r.reached) continue;
      ++reached;
      CHECK_FALSE(r.opened);
      CHECK(r.bytes == 0);
      CHECK(r.ms < 1500);
    }
  }
  REQUIRE(reached > 0);
  CHECK(bea.eng.snapshot().in == sp::view::in_phase::asking);  // the transfer never noticed
  bea.eng.on_event("accept", 1, "");
  ann.eng.wait_idle();
  bea.eng.wait_idle();
  INFO(ann.eng.snapshot().out_note);
  CHECK(ann.eng.snapshot().out == sp::view::out_phase::done);
  CHECK(read_bytes(s / "bea_received" / "clip.mov") == read_bytes(f));
}

TEST_CASE("driftwire internet: a wrong code is refused, and the code it guessed at dies", "[driftwire]") {
  scratch_dir s("driftwire_code_wrong");
  far_client bea(s / "bea_received", "Bea");
  far_client mal(s / "mal_received", "Mallory");
  far_client ann(s / "ann_received", "Ann");
  const fs::path f = s / "out" / "a.jpg";
  write_bytes(f, pattern(1000, 3));
  mal.pick({f});
  ann.pick({f});
  const std::string code = bea.make_code();
  // Mallory knows where Bea is (the places) but not the secret.
  auto c = sp::invite::decode(code);
  REQUIRE(c);
  c->secret[0] ^= 0x5a;
  mal.send_to(sp::invite::encode(*c));
  mal.eng.wait_idle();
  CHECK(mal.eng.snapshot().out == sp::view::out_phase::ended);
  CHECK(mal.eng.snapshot().out_note.find("did not work") != std::string::npos);
  REQUIRE(eventually([&] { return bea.eng.snapshot().code_note.find("wrong") != std::string::npos; }));
  CHECK(bea.eng.snapshot().in == sp::view::in_phase::none);  // nothing was offered there
  // The real code, after the wrong one: dead too (one attempt per code).
  ann.send_to(code);
  REQUIRE(eventually([&] { return ann.eng.snapshot().out == sp::view::out_phase::ended ||
                                  ann.eng.snapshot().out_attempt >= 2; }, 20));
  ann.eng.on_event("out_cancel", 1, "");
  ann.eng.wait_idle();
  CHECK(bea.eng.snapshot().in == sp::view::in_phase::none);
}

TEST_CASE("driftwire internet: an expired code is refused, and the sender says why and keeps trying until Cancel",
          "[driftwire]") {
  scratch_dir s("driftwire_code_expired");
  far_client bea(s / "bea_received", "Bea", 300);
  far_client ann(s / "ann_received", "Ann");
  const fs::path f = s / "out" / "a.jpg";
  write_bytes(f, pattern(1000, 4));
  ann.pick({f});
  const std::string code = bea.make_code();
  REQUIRE(eventually([&] {
    return bea.eng.snapshot().code_phase == static_cast<std::uint8_t>(sp::internet_receiver::phase::expired);
  }));
  ann.send_to(code);
  // The listener closed with the code: refused, round after round.
  REQUIRE(eventually([&] { return ann.eng.snapshot().out_attempt >= 2; }, 10));
  const auto v = ann.eng.snapshot();
  CHECK(v.out == sp::view::out_phase::reaching);
  CHECK(v.out_note.find("not listening") != std::string::npos);
  ann.eng.on_event("out_cancel", 1, "");
  ann.eng.wait_idle();
  CHECK(ann.eng.snapshot().out == sp::view::out_phase::ended);
  CHECK(ann.eng.snapshot().out_note == "Cancelled. Nothing was sent.");
}

TEST_CASE("driftwire internet: what is not a code is caught before anything is tried", "[driftwire]") {
  scratch_dir s("driftwire_code_junk");
  far_client ann(s / "ann_received", "Ann");
  const fs::path f = s / "out" / "a.jpg";
  write_bytes(f, pattern(1000, 5));
  ann.pick({f});
  ann.send_to("HELLO-WORL-D123");
  std::this_thread::sleep_for(std::chrono::milliseconds(100));
  const auto v = ann.eng.snapshot();
  CHECK(v.out == sp::view::out_phase::idle);
  CHECK(v.send_code_note.find("not a whole code") != std::string::npos);
}

TEST_CASE("driftwire internet: the offer asks for places, and places are read with care", "[driftwire]") {
  // #472 PR 5: only a sender that says so is sent msg::places.
  const std::vector<sp::outgoing_file> files{{"/x/a.jpg", "a.jpg", 10, 0, {}}};
  auto plain = sp::parse_offer(sp::offer_json(files));
  auto asks = sp::parse_offer(sp::offer_json(files, true));
  REQUIRE(plain);
  REQUIRE(asks);
  CHECK_FALSE(plain->handover);
  CHECK(asks->handover);
  // #472: "dht" only rides with "handover"; the places say so apart.
  auto dht_too = sp::parse_offer(sp::offer_json(files, true, true));
  auto dht_alone = sp::parse_offer(sp::offer_json(files, false, true));
  REQUIRE(dht_too);
  REQUIRE(dht_alone);
  CHECK(dht_too->dht);
  CHECK_FALSE(asks->dht);
  CHECK_FALSE(dht_alone->dht);
  CHECK(sp::places_dht(R"({"places":[],"dht":true})"));
  CHECK_FALSE(sp::places_dht(R"({"places":[]})"));
  CHECK_FALSE(sp::places_dht("junk"));
  {
    // The session's DHT keys: the same from the same secret and count of
    // rejoins, others from another secret or after another move.
    std::array<std::uint8_t, 32> a{}, b{};
    b[0] = 1;
    const auto ka = sp::handover_keys(a, 0), ka2 = sp::handover_keys(a, 0), kb = sp::handover_keys(b, 0);
    const auto ka1 = sp::handover_keys(a, 1);
    CHECK(ka.public_key == ka2.public_key);
    CHECK(ka.salt_base == ka2.salt_base);
    CHECK(ka.public_key != kb.public_key);
    CHECK(ka.box != kb.box);
    CHECK(ka.public_key != ka1.public_key);
    CHECK(ka.salt_base != ka1.salt_base);
  }
  const auto p = sp::parse_places(
      R"({"places":[{"a":"203.0.113.5","p":41000},{"a":"2001:db8::5","p":443},{"a":"not an address","p":1},)"
      R"({"a":"198.51.100.1","p":0},{"a":"198.51.100.2","p":70000},{"p":5},{"a":"198.51.100.3"}]})");
  REQUIRE(p.size() == 2);
  CHECK(p[0].address == "203.0.113.5");
  CHECK(p[0].port == 41000);
  CHECK(p[1].address == "2001:db8::5");
  std::string many = R"({"places":[)";
  for (int i = 0; i < 20; ++i) many += std::string(i ? "," : "") + R"({"a":"203.0.113.)" + std::to_string(i) + R"(","p":1})";
  many += "]}";
  CHECK(sp::parse_places(many).size() == sp::kMaxPlaces);
  CHECK(sp::parse_places("").empty());
  CHECK(sp::parse_places(R"({"places":5})").empty());
}

// #472 "Retries": failed rounds wait 1 s, 2 s, 5 s, 10 s, then every 30 s.
TEST_CASE("driftwire internet: failed rounds back off 1, 2, 5, 10, then 30 s", "[driftwire]") {
  CHECK(sp::backoff_ms(0) == 0);
  CHECK(sp::backoff_ms(-3) == 0);
  CHECK(sp::backoff_ms(1) == 1000);
  CHECK(sp::backoff_ms(2) == 2000);
  CHECK(sp::backoff_ms(3) == 5000);
  CHECK(sp::backoff_ms(4) == 10000);
  CHECK(sp::backoff_ms(5) == 30000);
  CHECK(sp::backoff_ms(1000) == 30000);
}

// ---- the self-host's router keeper (docs/plans/self-hosted.md §5, slice 4) ------------------------

namespace {

hp::options host_on_loopback(std::uint16_t gateway_port, std::uint16_t ssdp_port = 9) {
  hp::options o;
  o.router = on_loopback(gateway_port, ssdp_port);
  o.router.timeout_ms = 400;
  return o;
}

bool deletes_pcp(std::span<const std::uint8_t> req) {
  return req.size() >= 8 && req[4] == 0 && req[5] == 0 && req[6] == 0 && req[7] == 0;
}

// No line a log may carry names an address (rule 6).
void no_addresses(const std::vector<std::string>& lines) {
  for (const auto& l : lines) {
    INFO(l);
    CHECK(l.find("127.0.0.1") == std::string::npos);
    CHECK(l.find("81.2.69") == std::string::npos);
    CHECK(l.find("100.64") == std::string::npos);
    CHECK(l.find("192.168") == std::string::npos);
    CHECK(l.find("2a00:") == std::string::npos);
  }
}

}  // namespace

TEST_CASE("host ports: outside addresses are told apart", "[driftwire][host-ports]") {
  CHECK(hp::classify(addr("81.2.69.160")) == hp::outside_kind::public_address);
  CHECK(hp::classify(addr("100.64.0.1")) == hp::outside_kind::carrier_nat);
  CHECK(hp::classify(addr("100.127.255.254")) == hp::outside_kind::carrier_nat);
  CHECK(hp::classify(addr("100.128.0.1")) == hp::outside_kind::public_address);
  CHECK(hp::classify(addr("192.168.0.1")) == hp::outside_kind::double_nat);
  CHECK(hp::classify(addr("10.1.2.3")) == hp::outside_kind::double_nat);
  CHECK(hp::classify(addr("192.0.0.2")) == hp::outside_kind::carrier_nat);  // DS-Lite
  CHECK(hp::classify(addr("192.0.0.9")) == hp::outside_kind::double_nat);
  CHECK(hp::classify(addr("0.0.0.0")) == hp::outside_kind::unknown);       // a WAN that is down
  CHECK(hp::classify(addr("2a00:1450:4009:81f::200e")) == hp::outside_kind::public_address);
  CHECK(hp::classify(addr("fd00::1")) == hp::outside_kind::not_public);
}

TEST_CASE("host ports: the service and relay ports are mapped, renewed, and removed on stop", "[driftwire][host-ports]") {
  const auto outside = addr("81.2.69.160");
  std::atomic<int> maps{0}, deletes{0};
  udp_router router([&](std::span<const std::uint8_t> req) {
    if (deletes_pcp(req)) {
      ++deletes;
    } else if (req.size() >= 60) {
      ++maps;
    }
    return pcp_answer(req, outside, 0);
  });
  auto o = host_on_loopback(router.sock->port());
  o.lease_s = 2;  // renewed every second
  o.local_v6 = addr("2a00:1450:4009:81f::200e");
  {
    hp::keeper k({{.internal_port = 7878, .what = "service"}, {.internal_port = 8443, .what = "relay"}}, std::move(o));
    const auto r = k.status();
    REQUIRE(r.ports.size() == 2);
    for (const auto& p : r.ports) {
      CHECK(p.v4 == hp::port_state::mapped);
      CHECK(p.how == mp::method::pcp);
      CHECK(p.external_port == p.wanted.internal_port);
      CHECK_FALSE(p.v6);  // PCP answered: no UPnP search for a pinhole (#499)
      no_addresses(p.why);
    }
    CHECK(r.router_found);
    CHECK(r.kind == hp::outside_kind::public_address);
    REQUIRE(r.outside);
    CHECK(*r.outside == outside);
    CHECK(hp::advice(r).empty());
    CHECK(maps.load() == 2);
    CHECK(eventually([&] { return maps.load() >= 4; }, 10));
    CHECK(deletes.load() == 0);
  }
  CHECK(deletes.load() == 2);
}

TEST_CASE("host ports: the service's port is mapped for UDP too, at the same outside port, and removed on stop",
          "[driftwire][host-ports]") {
  const auto outside = addr("81.2.69.160");
  std::atomic<int> udp_maps{0}, udp_deletes{0}, tcp_deletes{0};
  std::atomic<std::uint16_t> udp_port_offered{0};  // 0: the port asked
  udp_router router([&](std::span<const std::uint8_t> req) {
    const bool udp = req.size() >= 60 && req[36] == 17;
    if (deletes_pcp(req)) {
      ++(udp ? udp_deletes : tcp_deletes);
    } else if (udp) {
      ++udp_maps;
    }
    return pcp_answer(req, outside, udp ? udp_port_offered.load() : 0);
  });
  {
    hp::keeper k({{.internal_port = 7878, .udp = true, .what = "service"}}, host_on_loopback(router.sock->port()));
    const auto r = k.status();
    REQUIRE(r.ports.size() == 1);
    CHECK(r.ports[0].v4 == hp::port_state::mapped);
    CHECK(r.ports[0].udp == hp::port_state::mapped);
    CHECK(udp_maps.load() == 1);
  }
  CHECK(tcp_deletes.load() == 1);
  CHECK(udp_deletes.load() == 1);

  // A router that puts UDP on another port: a phone dialling the TCP route's port could not find it.
  udp_maps = 0;
  udp_deletes = 0;
  tcp_deletes = 0;
  udp_port_offered = 50000;
  {
    hp::keeper k({{.internal_port = 7878, .udp = true, .what = "service"}}, host_on_loopback(router.sock->port()));
    const auto r = k.status();
    CHECK(r.ports[0].v4 == hp::port_state::mapped);
    CHECK(r.ports[0].udp == hp::port_state::refused);
    CHECK(udp_deletes.load() == 1);  // given back at once
  }
  CHECK(udp_deletes.load() == 1);  // and not held, so nothing more on stop
  CHECK(tcp_deletes.load() == 1);

  // A port that does not want UDP asks for none.
  udp_maps = 0;
  {
    hp::keeper k({{.internal_port = 8443, .what = "relay"}}, host_on_loopback(router.sock->port()));
    CHECK_FALSE(k.status().ports[0].udp);
  }
  CHECK(udp_maps.load() == 0);
}

TEST_CASE("host ports: SMB, NetBIOS and RDP are never forwarded, and no router is asked for them",
          "[driftwire][host-ports][host-users]") {
  for (const std::uint16_t p : std::initializer_list<std::uint16_t>{137, 138, 139, 445, 3389}) {
    INFO(p);
    CHECK_FALSE(hp::forwardable(p));
  }
  CHECK(hp::forwardable(7878));
  CHECK(hp::forwardable(443));
  const auto outside = addr("81.2.69.160");
  std::atomic<int> maps{0};
  udp_router router([&](std::span<const std::uint8_t> req) {
    if (req.size() >= 60 && !deletes_pcp(req)) ++maps;
    return pcp_answer(req, outside, 0);
  });
  auto o = host_on_loopback(router.sock->port());
  {
    // Whoever asks, and however: inside, outside, or as the fallback.
    hp::keeper k({{.internal_port = 445, .what = "share"},
                  {.internal_port = 139, .what = "netbios"},
                  {.internal_port = 3389, .what = "rdp"},
                  {.internal_port = 8445, .external_port = 445, .what = "outside 445"},
                  {.internal_port = 9000, .external_port = 9000, .fallback_external = 137, .what = "fallback 137"},
                  {.internal_port = 7878, .what = "service"}},
                 std::move(o));
    const auto r = k.status();
    REQUIRE(r.ports.size() == 6);
    for (std::size_t i = 0; i < 5; ++i) {
      INFO(i);
      CHECK(r.ports[i].v4 == hp::port_state::refused);
      REQUIRE(r.ports[i].why.size() == 1);
      CHECK(r.ports[i].why[0] == hp::kNeverForwarded);
      CHECK_FALSE(r.ports[i].v6);
    }
    CHECK(r.ports[5].v4 == hp::port_state::mapped);
    CHECK(maps.load() == 1);  // the service's alone
    // Never advised to forward one by hand either.
    for (const auto& line : hp::advice(r)) {
      INFO(line);
      CHECK(line.find("445") == std::string::npos);
      CHECK(line.find("139") == std::string::npos);
      CHECK(line.find("3389") == std::string::npos);
    }
  }
}

TEST_CASE("host ports: UPnP maps the port and an IPv6 pinhole, and removes both; the ledger goes", "[driftwire][host-ports]") {
  upnp_router upnp;
  auto quiet = sp::net::open_udp(false, 1, true);
  REQUIRE(quiet);
  scratch_dir dir("host_ports_ledger");
  const std::string ledger = (dir / "router.ledger").string();
  auto o = host_on_loopback((*quiet)->port(), upnp.ssdp->port());
  o.ledger = ledger;
  o.local_v6 = addr("2a00:1450:4009:81f::200e");
  {
    hp::keeper k({{.internal_port = 7878, .what = "service"}}, std::move(o));
    const auto r = k.status();
    REQUIRE(r.ports.size() == 1);
    CHECK(r.ports[0].v4 == hp::port_state::mapped);
    CHECK(r.ports[0].how == mp::method::upnp);
    CHECK(r.ports[0].external_port == 7878);
    CHECK(r.ports[0].v6 == hp::port_state::mapped);
    CHECK(r.kind == hp::outside_kind::public_address);
    CHECK(std::filesystem::exists(ledger));  // a crash now: the next start removes them
    const auto listed = mp::parse_ledger([&] {
      std::ifstream f(ledger, std::ios::binary);
      return std::string(std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>());
    }());
    REQUIRE(listed);
    CHECK(listed->second.size() == 2);  // the forward and the pinhole
  }
  CHECK_FALSE(std::filesystem::exists(ledger));
  const auto seen = upnp.seen();
  auto count = [&](const char* op) {
    return std::count_if(seen.begin(), seen.end(), [&](const std::string& s) { return s.find(op) != std::string::npos; });
  };
  CHECK(count("#AddPortMapping") == 1);
  CHECK(count("#AddPinhole") == 1);
  CHECK(count("#DeletePortMapping") == 1);
  CHECK(count("#DeletePinhole") == 1);
}

TEST_CASE("host ports: the relay's 443 that someone else forwards is left alone and its own port asked instead",
          "[driftwire][host-ports]") {
  upnp_router upnp;
  upnp.igd2 = false;
  upnp.existing_443 = "192.168.1.50";  // the person's own web server
  auto quiet = sp::net::open_udp(false, 1, true);
  REQUIRE(quiet);
  hp::keeper k({{.internal_port = 8443, .external_port = 443, .fallback_external = 8443, .v6 = false, .what = "relay"}},
               host_on_loopback((*quiet)->port(), upnp.ssdp->port()));
  const auto r = k.status();
  REQUIRE(r.ports.size() == 1);
  CHECK(r.ports[0].v4 == hp::port_state::mapped);
  CHECK(r.ports[0].external_port == 8443);
  const auto seen = upnp.seen();
  // One AddPortMapping (for 8443): 443 was looked up and never asked for.
  CHECK(std::count_if(seen.begin(), seen.end(), [](const std::string& s) { return s.find("#AddPortMapping") != std::string::npos; }) == 1);
}

TEST_CASE("host ports: carrier-grade NAT is named, and no forward is offered as the fix", "[driftwire][host-ports]") {
  SECTION("NAT-PMP says the address") {
    const auto cgnat = addr("100.64.12.34");
    udp_router router([&](std::span<const std::uint8_t> req) { return nat_pmp_answer(req, cgnat); });
    hp::keeper k({{.internal_port = 7878, .what = "service"}}, host_on_loopback(router.sock->port()));
    const auto r = k.status();
    CHECK(r.ports[0].v4 == hp::port_state::refused);
    CHECK(r.kind == hp::outside_kind::carrier_nat);
    const auto a = hp::advice(r);
    REQUIRE_FALSE(a.empty());
    CHECK(a[0].find("carrier-grade NAT") != std::string::npos);
    CHECK(std::any_of(a.begin(), a.end(), [](const std::string& l) { return l.find("rented server") != std::string::npos; }));
    CHECK(std::none_of(a.begin(), a.end(), [](const std::string& l) { return l.find("Forward") != std::string::npos; }));
    no_addresses(a);
    no_addresses(r.ports[0].why);
  }
  SECTION("PCP's answer says it") {
    const auto cgnat = addr("100.64.12.34");
    std::atomic<int> deletes{0};
    udp_router router([&](std::span<const std::uint8_t> req) {
      if (deletes_pcp(req)) ++deletes;
      return pcp_answer(req, cgnat, 0);
    });
    {
      hp::keeper k({{.internal_port = 7878, .what = "service"}}, host_on_loopback(router.sock->port()));
      CHECK(k.status().kind == hp::outside_kind::carrier_nat);
      CHECK(k.status().ports[0].v4 == hp::port_state::refused);
      CHECK(deletes.load() == 1);  // the mapping a non-public address got is not kept
    }
    CHECK(deletes.load() == 1);  // nothing held, nothing more to remove
  }
}

TEST_CASE("host ports: double NAT is named, with the port to forward", "[driftwire][host-ports]") {
  const auto inner = addr("192.168.0.2");
  udp_router router([&](std::span<const std::uint8_t> req) { return nat_pmp_answer(req, inner); });
  hp::keeper k({{.internal_port = 7878, .what = "service"}}, host_on_loopback(router.sock->port()));
  const auto r = k.status();
  CHECK(r.kind == hp::outside_kind::double_nat);
  CHECK(r.ports[0].v4 == hp::port_state::refused);
  const auto a = hp::advice(r);
  REQUIRE(a.size() == 2);
  CHECK(a[0].find("double NAT") != std::string::npos);
  CHECK(a[1] == "Forward TCP port 7878 on your router to this computer (the service).");
  no_addresses(a);
}

TEST_CASE("host ports: a router that offers nothing gets the one port to forward by hand", "[driftwire][host-ports]") {
  auto quiet = sp::net::open_udp(false, 1, true);
  REQUIRE(quiet);
  hp::keeper k({{.internal_port = 7878, .what = "service"},
                {.internal_port = 8443, .external_port = 443, .fallback_external = 8443, .what = "relay"}},
               host_on_loopback((*quiet)->port()));
  const auto r = k.status();
  REQUIRE(r.ports.size() == 2);
  CHECK(r.ports[0].v4 == hp::port_state::not_offered);
  CHECK(r.ports[1].v4 == hp::port_state::not_offered);
  CHECK(r.kind == hp::outside_kind::unknown);
  CHECK_FALSE(r.outside);
  const auto a = hp::advice(r);
  REQUIRE(a.size() == 3);
  CHECK(a[0].find("did not answer") != std::string::npos);
  CHECK(a[0].find("If you already forward these by hand, nothing more is needed.") != std::string::npos);
  CHECK(a[1] == "Forward TCP port 7878 on your router to this computer (the service).");
  CHECK(a[2] == "Forward TCP port 8443 on your router to this computer (the relay); outside port 443 instead if "
                "nothing else uses it.");
  no_addresses(a);
}

TEST_CASE("host ports: a new outside address is told at once", "[driftwire][host-ports]") {
  std::mutex m;
  auto outside = addr("81.2.69.160");
  udp_router router([&](std::span<const std::uint8_t> req) {
    std::lock_guard lock(m);
    return nat_pmp_answer(req, outside);
  });
  std::mutex seen_m;
  std::vector<sp::net::address> told;
  auto o = host_on_loopback(router.sock->port());
  o.check_every_ms = 100;
  o.on_outside_changed = [&](const sp::net::address& a) {
    std::lock_guard lock(seen_m);
    told.push_back(a);
  };
  hp::keeper k({{.internal_port = 7878, .what = "service"}}, std::move(o));
  CHECK(k.status().ports[0].v4 == hp::port_state::mapped);
  CHECK(k.status().ports[0].external_port == 40001);  // the stand-in's choice, kept (no fallback)
  std::this_thread::sleep_for(std::chrono::milliseconds(350));
  {
    std::lock_guard lock(seen_m);
    CHECK(told.empty());  // the same address: nothing to tell
  }
  {
    std::lock_guard lock(m);
    outside = addr("81.2.69.161");
  }
  CHECK(eventually([&] {
    std::lock_guard lock(seen_m);
    return told.size() == 1 && told[0] == addr("81.2.69.161");
  }, 5));
  CHECK(*k.status().outside == addr("81.2.69.161"));
  {
    std::lock_guard lock(m);
    outside = addr("100.64.0.9");  // the provider moved the home behind its NAT
  }
  CHECK(eventually([&] { return k.status().kind == hp::outside_kind::carrier_nat; }, 5));
  std::this_thread::sleep_for(std::chrono::milliseconds(300));
  std::lock_guard lock(seen_m);
  CHECK(told.size() == 1);  // carrier NAT's address is never told (a name must not point there)
}

// ---- the router keeper in the running host (docs/plans/self-hosted.md §5, slice 5) ---------------

namespace {

namespace cli = mv::driftwire::cli;

std::string state_of(const cli::host_layout& l) {
  std::ifstream f(fs::path(l.state), std::ios::binary);
  return std::string((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
}

// A host folder sharing one folder, serve.json on port 0 (the test build).
cli::host_layout host_sharing(const fs::path& root, std::uint16_t port = 0) {
  fs::create_directories(root / "Photos");
  const cli::host_layout l = cli::host_layout_of(utf8(root / "data"));
  REQUIRE(cli::make_host_folders(l));
  mv::driftwire::serve::config c;
  c.port = port;
  c.name = "Test PC";
  mv::driftwire::serve::root_config r;
  r.id = "a1a1a1a1a1a1a1a1";
  r.label = "Photos";
  r.path = utf8(root / "Photos");
  c.roots.push_back(r);
  write_text(fs::path(l.serve_config), mv::driftwire::serve::config_json(c));
  return l;
}

cli::host_service_options host_on(const cli::host_layout& l, std::uint16_t router_port) {
  cli::host_service_options o;
  o.where = l;
  o.loopback_only = true;
  o.any_port = true;
  o.config_every_ms = 100;
  o.roots_every_ms = 100000;
  o.retry_ms = 200;
  o.power = false;
  o.present = [](const mv::driftwire::serve::root_config&) { return true; };
  o.locate = [](const mv::driftwire::serve::root_config& r) -> std::optional<std::string> { return r.path; };
  o.keepers.router = [router_port] {
    cli::router_keeper_config c;
    c.ports = host_on_loopback(router_port);
    c.on_loopback = true;
    return cli::make_router_keeper(std::move(c));
  };
  return o;
}

}  // namespace

TEST_CASE("host ports in the running host: the service's port, the relay's with the VPN on, gone on stop",
          "[driftwire][host-setup][host-ports]") {
  const auto outside = addr("81.2.69.160");
  std::atomic<int> maps{0}, deletes{0};
  udp_router router([&](std::span<const std::uint8_t> req) {
    if (deletes_pcp(req)) {
      ++deletes;
    } else if (req.size() >= 60) {
      ++maps;
    }
    return pcp_answer(req, outside, 0);
  });
  scratch_dir s("host_router_keeper");
  const cli::host_layout l = host_sharing(s.root());
  std::string why;
  auto host = cli::host_service::start(host_on(l, router.sock->port()), why);
  REQUIRE(host);
  REQUIRE(eventually([&] {
    const std::string st = state_of(l);
    return st.find("router      service ") != std::string::npos && st.find("open (PCP, UDP too)") != std::string::npos &&
           st.find("\"service_outside_port\":" + std::to_string(host->snapshot().service_port)) != std::string::npos;
  }, 10));
  CHECK(state_of(l).find("relay ") == std::string::npos);  // VPN off: the relay's port stays closed
  CHECK(state_of(l).find("81.2.69") == std::string::npos);  // no address in the status (rule 6)

  // The VPN on (another terminal's `host vpn on`): the relay's port asked for too.
  cli::host_settings on;
  on.vpn = true;
  on.look = false;  // the plain relay's port (the look's mapping: wanted_ports' test)
  write_text(fs::path(l.settings), cli::host_settings_json(on));
  REQUIRE(eventually([&] {
    const std::string st = state_of(l);
    return st.find("\"relay_outside_port\":") != std::string::npos && st.find(", relay ") != std::string::npos;
  }, 10));
  // `host status` shows the router's line.
  {
    std::string out;
    {
      const cli::print_capture cap(out);
      const auto lock = mv::driftwire::net::try_lock_instance(l.lock);  // as the supervisor holds it
      cli::args a;
      a.cmd = cli::command::host;
      a.host = cli::host_action::status;
      a.data = utf8(s / "data");
      CHECK(cli::run_host(a, true, "0.0.0") == 0);
    }
    CHECK(out.find("router      service ") != std::string::npos);
    CHECK(out.find("VPN         on") != std::string::npos);
  }
  const int held = deletes.load();
  host->stop();
  CHECK(deletes.load() >= held + 2);  // both forwards removed on stop
  CHECK(maps.load() >= 3);
}

TEST_CASE("host ports in the running host: a router silent at the start is asked again", "[driftwire][host-setup][host-ports]") {
  // A start at login before the network is up: the router answers nothing, then it does.
  const auto outside = addr("81.2.69.160");
  std::atomic<bool> answering{false};
  std::atomic<int> deletes{0};
  udp_router router([&](std::span<const std::uint8_t> req) -> std::vector<std::uint8_t> {
    if (!answering.load()) return {};
    if (deletes_pcp(req)) ++deletes;
    return pcp_answer(req, outside, 0);
  });
  scratch_dir s("host_router_retry");
  const cli::host_layout l = host_sharing(s.root());
  auto o = host_on(l, router.sock->port());
  o.keepers.router = [port = router.sock->port()] {
    cli::router_keeper_config c;
    c.ports = host_on_loopback(port);
    c.on_loopback = true;
    c.retry_ms = {300};
    return cli::make_router_keeper(std::move(c));
  };
  std::string why;
  auto host = cli::host_service::start(o, why);
  REQUIRE(host);
  REQUIRE(eventually([&] { return state_of(l).find(" not opened automatically") != std::string::npos; }, 10));
  CHECK(state_of(l).find("forward these by hand, nothing more is needed") != std::string::npos);
  answering.store(true);
  REQUIRE(eventually([&] { return state_of(l).find("open (PCP, UDP too)") != std::string::npos; }, 10));
  host->stop();
  CHECK(deletes.load() >= 1);
}

TEST_CASE("host setup: the router step behind carrier NAT says so, and what would help", "[driftwire][host-setup]") {
  const auto cgnat = addr("100.64.12.34");
  udp_router router([&](std::span<const std::uint8_t> req) { return nat_pmp_answer(req, cgnat); });
  scratch_dir s("host_setup_cgnat");
  const cli::host_layout l = host_sharing(s.root(), 7878);  // setup asks for serve.json's port
  cli::setup_world w;
  w.loopback = true;
  w.any_port = true;
  w.router = host_on_loopback(router.sock->port());
  // No DuckDNS question: the test build has no stand-in for it here.
  std::deque<std::string> answers = {"", "",      // no other folder, no backup folder
                                     "n",         // no phone now
                                     "",          // the VPN: off
                                     "n"};        // not at login
  std::string said;
  cli::setup_io io;
  io.ask = [&](const std::string& prompt, bool) -> std::optional<std::string> {
    said += prompt;
    if (answers.empty()) return std::nullopt;
    std::string a = answers.front();
    answers.pop_front();
    return a;
  };
  io.say = [&](const std::string& t) { said += t; };
  io.colour = false;
  CHECK(cli::host_setup(l, io, w) == 0);
  CHECK(answers.empty());
  INFO(said);
  CHECK(said.find("carrier-grade NAT") != std::string::npos);
  CHECK(said.find("rented server") != std::string::npos);
  CHECK(said.find("Phones still reach this computer at home.") != std::string::npos);
  CHECK(said.find("100.64") == std::string::npos);
  CHECK_FALSE(fs::exists(fs::path(l.folder) / "setup-router.ledger"));  // the probe's forwards are gone
}
