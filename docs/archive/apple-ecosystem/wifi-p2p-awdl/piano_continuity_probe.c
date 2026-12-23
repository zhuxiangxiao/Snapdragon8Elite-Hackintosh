// SPDX-License-Identifier: BSD-2-Clause-Patent
// Standalone pure-C11 Continuity, Dynamic Interface, MAC Identity & Bonjour/mDNS Readiness Probe
// Compiles cleanly with:
//   - Linux host clang:  clang -std=c11 -O2 -g -Wall -Wextra -Werror -fsanitize=address,undefined piano_continuity_probe.c -o piano_continuity_probe_host
//   - Debian Darwin CC:  darwin-a830-cc -target arm64e-apple-macos27.0 -std=c11 -O2 -Wall -Wextra -Werror -Wl,-headerpad_max_install_names piano_continuity_probe.c -o piano-continuity-probe
// Zero CLT or Swift dependencies.
#ifdef __APPLE__
#ifndef _DARWIN_C_SOURCE
#define _DARWIN_C_SOURCE 1
#endif
#else
#define _POSIX_C_SOURCE 200809L
#endif

#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef __APPLE__
#include <sys/types.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <arpa/inet.h>
#include <dns_sd.h>
#include <fcntl.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <net/if_dl.h>
#include <net/if_media.h>
#include <netinet/in.h>
#include <poll.h>
#include <unistd.h>
#endif

// Mirror BSD <net/if_media.h> constants verified in MacOSX26.1.sdk so Linux --self-test
// exercises the exact same IEEE 802.11 media classification logic.
#ifndef IFM_IEEE80211
#define PIANO_IFM_IEEE80211 0x00000080u
#else
#define PIANO_IFM_IEEE80211 ((uint32_t)IFM_IEEE80211)
#endif
#ifndef IFM_NMASK
#define PIANO_IFM_NMASK 0x000000e0u
#else
#define PIANO_IFM_NMASK ((uint32_t)IFM_NMASK)
#endif
#ifndef IFM_AVALID
#define PIANO_IFM_AVALID 0x00000001u
#else
#define PIANO_IFM_AVALID ((uint32_t)IFM_AVALID)
#endif
#ifndef IFM_ACTIVE
#define PIANO_IFM_ACTIVE 0x00000002u
#else
#define PIANO_IFM_ACTIVE ((uint32_t)IFM_ACTIVE)
#endif

enum piano_if_class {
  PIANO_IF_UNKNOWN = 0,
  PIANO_IF_EN0_PRIMARY,
  PIANO_IF_EN_OTHER,
  PIANO_IF_AWDL,
  PIANO_IF_LLW,
  PIANO_IF_P2P,
  PIANO_IF_UTUN,
  PIANO_IF_LOOPBACK,
  PIANO_IF_BRIDGE,
};

struct piano_en_candidate {
  char name[16];
  unsigned int ifindex;
  int up;
  int running;
  int multicast;
  int has_mac;
  uint8_t mac[6];
  int media_checked;
  int media_ok;
  int is_ieee80211;
  uint32_t ifm_current;
  uint32_t ifm_status;
};

static int piano_is_en0_to_en9(const char *name)
{
  return name && name[0] == 'e' && name[1] == 'n' && name[2] >= '0' &&
         name[2] <= '9' && name[3] == '\0';
}

static enum piano_if_class piano_classify_ifname(const char *name)
{
  if (!name || !name[0]) return PIANO_IF_UNKNOWN;
  if (strcmp(name, "en0") == 0) return PIANO_IF_EN0_PRIMARY;
  if (strncmp(name, "en", 2) == 0 && name[2] >= '0' && name[2] <= '9') {
    return PIANO_IF_EN_OTHER;
  }
  if (strncmp(name, "awdl", 4) == 0) return PIANO_IF_AWDL;
  if (strncmp(name, "llw", 3) == 0) return PIANO_IF_LLW;
  if (strncmp(name, "p2p", 3) == 0) return PIANO_IF_P2P;
  if (strncmp(name, "utun", 4) == 0) return PIANO_IF_UTUN;
  if (strncmp(name, "lo", 2) == 0) return PIANO_IF_LOOPBACK;
  if (strncmp(name, "bridge", 6) == 0) return PIANO_IF_BRIDGE;
  return PIANO_IF_UNKNOWN;
}

static const char *piano_if_class_name(enum piano_if_class cls)
{
  switch (cls) {
  case PIANO_IF_EN0_PRIMARY: return "en0-primary";
  case PIANO_IF_EN_OTHER: return "en-secondary";
  case PIANO_IF_AWDL: return "awdl";
  case PIANO_IF_LLW: return "llw";
  case PIANO_IF_P2P: return "p2p";
  case PIANO_IF_UTUN: return "utun";
  case PIANO_IF_LOOPBACK: return "loopback";
  case PIANO_IF_BRIDGE: return "bridge";
  default: return "other";
  }
}

static int piano_is_placeholder_mac(const uint8_t mac[6])
{
  static const uint8_t kPlaceholder[6] = {0x02u, 0x50u, 0x49u, 0x41u, 0x4eu, 0x01u};
  if (!mac) return 0;
  return memcmp(mac, kPlaceholder, sizeof(kPlaceholder)) == 0;
}

static int piano_is_usable_unicast_mac(const uint8_t mac[6])
{
  if (!mac) return 0;
  if (mac[0] & 0x01u) return 0;
  uint8_t nonzero = 0;
  for (size_t i = 0; i < 6; ++i) nonzero |= mac[i];
  return nonzero != 0;
}

static const char *piano_mac_identity_tag(const uint8_t mac[6], int has_mac)
{
  if (!has_mac || !piano_is_usable_unicast_mac(mac)) return "INVALID-MAC";
  if (piano_is_placeholder_mac(mac)) return "PLACEHOLDER-02:50:49:41:4e:01";
  return "UNIQUE-UNICAST";
}

static const char *piano_en_transport_tag(const struct piano_en_candidate *cand)
{
  if (!cand) return "NONE";
  if (cand->media_ok && cand->is_ieee80211) return "IEEE80211";
  if (cand->up && cand->running && cand->has_mac &&
      piano_is_usable_unicast_mac(cand->mac)) {
    return "ETHER-BACKED";
  }
  return "NONE";
}

static int piano_select_active_wifi_en(const struct piano_en_candidate *cands,
                                       size_t count)
{
  if (!cands || count == 0) return -1;
  int best_idx = -1;
  int best_score = 0;

  // Pass 1: Prefer native IEEE 802.11 media interfaces (PianoWifi80211)
  for (size_t i = 0; i < count; ++i) {
    if (!cands[i].media_ok || !cands[i].is_ieee80211) continue;
    int score = 1;
    if (cands[i].up) score += 2;
    if (cands[i].running) score += 4;
    if (cands[i].has_mac && piano_is_usable_unicast_mac(cands[i].mac) &&
        !piano_is_placeholder_mac(cands[i].mac)) {
      score += 1;
    }
    if (score > best_score) {
      best_score = score;
      best_idx = (int)i;
    }
  }
  if (best_idx >= 0) return best_idx;

  // Pass 2: Fallback to active Ethernet-backed Wi-Fi interfaces
  // (e.g., PianoWifiEthernet IOEthernetController reporting 0x100020)
  for (size_t i = 0; i < count; ++i) {
    if (!cands[i].up || !cands[i].running || !cands[i].has_mac ||
        !piano_is_usable_unicast_mac(cands[i].mac)) {
      continue;
    }
    int score = 1;
    if (cands[i].media_ok && (cands[i].ifm_status & PIANO_IFM_ACTIVE)) score += 4;
    if (!piano_is_placeholder_mac(cands[i].mac)) score += 2;
    if (strcmp(cands[i].name, "en0") == 0) score += 1;
    if (score > best_score) {
      best_score = score;
      best_idx = (int)i;
    }
  }
  return best_idx;
}

static int piano_is_ipv6_link_local(const uint8_t addr[16])
{
  if (!addr) return 0;
  return addr[0] == 0xfeu && (addr[1] & 0xc0u) == 0x80u;
}

static int piano_decode_ifm_ieee80211(uint32_t ifm_current, uint32_t ifm_status,
                                      char *out, size_t cap)
{
  if (!out || cap == 0) return 0;
  const int is_80211 = (ifm_current & PIANO_IFM_NMASK) == PIANO_IFM_IEEE80211;
  const int valid = (ifm_status & PIANO_IFM_AVALID) != 0;
  const int active = (ifm_status & PIANO_IFM_ACTIVE) != 0;
  snprintf(out, cap, "media=%s(0x%x) status=0x%x[valid=%d,active=%d]",
           is_80211 ? "IEEE80211" : "NON-80211", ifm_current, ifm_status, valid,
           active);
  return is_80211;
}

// Clean-room RFC 1035 / RFC 6762 DNS-SD PTR query packet encoder & bounded parser
static size_t piano_build_mdns_ptr_query(const char *fqdn, uint16_t txid,
                                         uint8_t *out, size_t cap)
{
  if (!fqdn || !out || cap < 18) return 0;
  memset(out, 0, 12);
  out[0] = (uint8_t)(txid >> 8);
  out[1] = (uint8_t)(txid & 0xffu);
  out[5] = 1;  // QDCOUNT = 1

  size_t pos = 12;
  const char *p = fqdn;
  while (*p) {
    const char *dot = strchr(p, '.');
    size_t len = dot ? (size_t)(dot - p) : strlen(p);
    if (len == 0) {
      if (dot && dot[1] == '\0') break;
      return 0;
    }
    if (len > 63 || pos + 1 + len + 5 > cap) return 0;
    out[pos++] = (uint8_t)len;
    memcpy(out + pos, p, len);
    pos += len;
    if (!dot) break;
    p = dot + 1;
  }
  if (pos + 5 > cap) return 0;
  out[pos++] = 0;     // root terminator
  out[pos++] = 0x00;  // QTYPE = PTR (12)
  out[pos++] = 0x0c;
  out[pos++] = 0x00;  // QCLASS = IN (1)
  out[pos++] = 0x01;
  return pos;
}

static int piano_validate_dns_packet_header(const uint8_t *pkt, size_t len,
                                            uint16_t *qdcount,
                                            uint16_t *ancount)
{
  if (!pkt || len < 12) return 0;
  if (qdcount) *qdcount = (uint16_t)((pkt[4] << 8) | pkt[5]);
  if (ancount) *ancount = (uint16_t)((pkt[6] << 8) | pkt[7]);
  return 1;
}

static int run_self_test(void)
{
  int failures = 0;
#define ST_CHECK(c)                                                   \
  do {                                                                \
    if (!(c)) {                                                       \
      fprintf(stderr, "SELF-TEST FAIL %s:%d: %s\n", __FILE__,         \
              __LINE__, #c);                                          \
      ++failures;                                                     \
    }                                                                 \
  } while (0)

  ST_CHECK(piano_classify_ifname("en0") == PIANO_IF_EN0_PRIMARY);
  ST_CHECK(piano_classify_ifname("en1") == PIANO_IF_EN_OTHER);
  ST_CHECK(piano_classify_ifname("en9") == PIANO_IF_EN_OTHER);
  ST_CHECK(piano_is_en0_to_en9("en0") == 1);
  ST_CHECK(piano_is_en0_to_en9("en9") == 1);
  ST_CHECK(piano_is_en0_to_en9("en10") == 0);
  ST_CHECK(piano_is_en0_to_en9("awdl0") == 0);
  ST_CHECK(piano_classify_ifname("awdl0") == PIANO_IF_AWDL);
  ST_CHECK(piano_classify_ifname("llw0") == PIANO_IF_LLW);
  ST_CHECK(piano_classify_ifname("p2p0") == PIANO_IF_P2P);
  ST_CHECK(piano_classify_ifname("utun3") == PIANO_IF_UTUN);
  ST_CHECK(piano_classify_ifname("lo0") == PIANO_IF_LOOPBACK);
  ST_CHECK(piano_classify_ifname(NULL) == PIANO_IF_UNKNOWN);
  ST_CHECK(strcmp(piano_if_class_name(PIANO_IF_EN0_PRIMARY), "en0-primary") == 0);
  ST_CHECK(strcmp(piano_if_class_name(PIANO_IF_AWDL), "awdl") == 0);
  ST_CHECK(strcmp(piano_if_class_name(PIANO_IF_LLW), "llw") == 0);
  ST_CHECK(strcmp(piano_if_class_name(PIANO_IF_UTUN), "utun") == 0);

  // MAC placeholder vs per-unit unique unicast detection
  const uint8_t mac_placeholder[6] = {0x02u, 0x50u, 0x49u, 0x41u, 0x4eu, 0x01u};
  const uint8_t mac_unique[6] = {0x02u, 0xaau, 0xbbu, 0xccu, 0xddu, 0xeeu};
  const uint8_t mac_multicast[6] = {0x01u, 0x00u, 0x5eu, 0x00u, 0x00u, 0xfbu};
  const uint8_t mac_zero[6] = {0, 0, 0, 0, 0, 0};
  ST_CHECK(piano_is_placeholder_mac(mac_placeholder) == 1);
  ST_CHECK(piano_is_usable_unicast_mac(mac_placeholder) == 1);
  ST_CHECK(strcmp(piano_mac_identity_tag(mac_placeholder, 1),
                  "PLACEHOLDER-02:50:49:41:4e:01") == 0);
  ST_CHECK(piano_is_placeholder_mac(mac_unique) == 0);
  ST_CHECK(piano_is_usable_unicast_mac(mac_unique) == 1);
  ST_CHECK(strcmp(piano_mac_identity_tag(mac_unique, 1), "UNIQUE-UNICAST") == 0);
  ST_CHECK(piano_is_usable_unicast_mac(mac_multicast) == 0);
  ST_CHECK(piano_is_usable_unicast_mac(mac_zero) == 0);
  ST_CHECK(piano_is_usable_unicast_mac(NULL) == 0);
  ST_CHECK(strcmp(piano_mac_identity_tag(mac_unique, 0), "INVALID-MAC") == 0);

  // Dynamic en0..en9 Wi-Fi interface selection (IEEE 802.11 + Ethernet-backed fallback)
  struct piano_en_candidate cands[3];
  memset(cands, 0, sizeof(cands));
  snprintf(cands[0].name, sizeof(cands[0].name), "en0");
  cands[0].up = 1;
  cands[0].running = 1;
  cands[0].has_mac = 1;
  memcpy(cands[0].mac, mac_placeholder, 6);
  cands[0].media_checked = 1;
  cands[0].media_ok = 1;
  cands[0].is_ieee80211 = 0;  // wired / null Ethernet on en0
  cands[0].ifm_current = 0x100020u;
  cands[0].ifm_status = 0x3u;

  snprintf(cands[1].name, sizeof(cands[1].name), "en1");
  cands[1].up = 1;
  cands[1].running = 0;
  cands[1].has_mac = 1;
  memcpy(cands[1].mac, mac_unique, 6);
  cands[1].media_checked = 1;
  cands[1].media_ok = 1;
  cands[1].is_ieee80211 = 1;

  snprintf(cands[2].name, sizeof(cands[2].name), "en2");
  cands[2].up = 1;
  cands[2].running = 1;
  cands[2].has_mac = 1;
  memcpy(cands[2].mac, mac_unique, 6);
  cands[2].media_checked = 1;
  cands[2].media_ok = 1;
  cands[2].is_ieee80211 = 1;
  cands[2].ifm_current = 0x100020u;
  cands[2].ifm_status = 0x3u;

  ST_CHECK(piano_select_active_wifi_en(cands, 3) == 2);
  ST_CHECK(strcmp(piano_en_transport_tag(&cands[2]), "IEEE80211") == 0);
  cands[2].is_ieee80211 = 0;
  ST_CHECK(piano_select_active_wifi_en(cands, 3) == 1);
  cands[1].is_ieee80211 = 0;
  // Pass 2 selects active unique-MAC Ethernet-backed Wi-Fi (cands[2]) over placeholder en0
  ST_CHECK(piano_select_active_wifi_en(cands, 3) == 2);
  ST_CHECK(strcmp(piano_en_transport_tag(&cands[2]), "ETHER-BACKED") == 0);
  cands[2].running = 0;
  // When cands[2] goes down, active cands[0] wins via Pass 2
  ST_CHECK(piano_select_active_wifi_en(cands, 3) == 0);
  ST_CHECK(strcmp(piano_en_transport_tag(&cands[0]), "ETHER-BACKED") == 0);
  cands[0].running = 0;
  ST_CHECK(piano_select_active_wifi_en(cands, 3) == -1);
  ST_CHECK(strcmp(piano_en_transport_tag(&cands[0]), "NONE") == 0);
  ST_CHECK(strcmp(piano_en_transport_tag(NULL), "NONE") == 0);
  ST_CHECK(piano_select_active_wifi_en(NULL, 0) == -1);

  const uint8_t ll_valid[16] = {0xfeu, 0x80u, 0, 0, 0, 0, 0, 0,
                                0x02u, 0x50u, 0x49u, 0xffu, 0xfeu, 0x41u, 0x4eu, 0x04u};
  const uint8_t ll_ula[16] = {0xfdu, 0x00u, 0, 0, 0, 0, 0, 0,
                              0, 0, 0, 0, 0, 0, 0, 1};
  ST_CHECK(piano_is_ipv6_link_local(ll_valid) == 1);
  ST_CHECK(piano_is_ipv6_link_local(ll_ula) == 0);
  ST_CHECK(piano_is_ipv6_link_local(NULL) == 0);

  char media_buf[128] = {0};
  ST_CHECK(piano_decode_ifm_ieee80211(0x80u, 0x3u, media_buf,
                                      sizeof(media_buf)) == 1);
  ST_CHECK(strstr(media_buf, "IEEE80211") != NULL);
  ST_CHECK(strstr(media_buf, "active=1") != NULL);
  ST_CHECK(piano_decode_ifm_ieee80211(0x20u, 0x3u, media_buf,
                                      sizeof(media_buf)) == 0);
  ST_CHECK(strstr(media_buf, "NON-80211") != NULL);

  static const char *const kTestServices[] = {
      "_hap._tcp.local.",
      "_matter._tcp.local.",
      "_homekit._tcp.local.",
      "_airplay._tcp.local.",
      "_raop._tcp.local.",
      "_companion-link._tcp.local.",
      "_rdlink._tcp.local.",
      "_airdrop._tcp.local.",
  };
  for (size_t i = 0; i < sizeof(kTestServices) / sizeof(kTestServices[0]); ++i) {
    uint8_t dns[128] = {0};
    const size_t qlen = piano_build_mdns_ptr_query(
        kTestServices[i], (uint16_t)(0x1234u + i), dns, sizeof(dns));
    ST_CHECK(qlen > 17 && qlen < sizeof(dns));
    uint16_t qd = 0, an = 0;
    ST_CHECK(piano_validate_dns_packet_header(dns, qlen, &qd, &an) == 1);
    ST_CHECK(qd == 1 && an == 0);
    ST_CHECK(dns[qlen - 4] == 0x00 && dns[qlen - 3] == 0x0c);  // QTYPE=PTR
    ST_CHECK(dns[qlen - 2] == 0x00 && dns[qlen - 1] == 0x01);  // QCLASS=IN
  }
  uint8_t short_dns[12] = {0};
  ST_CHECK(piano_build_mdns_ptr_query("_airplay._tcp.local", 1, short_dns, 10) == 0);
  ST_CHECK(piano_validate_dns_packet_header(short_dns, 11, NULL, NULL) == 0);

#undef ST_CHECK
  if (failures != 0) {
    printf("piano_continuity_probe --self-test: %d failure(s)\n", failures);
    return 1;
  }
  printf("piano_continuity_probe --self-test: ALL TESTS PASSED\n");
  return 0;
}

#ifdef __APPLE__
struct browse_ctx {
  const char *regtype;
  int seen;
};

static void browse_cb(DNSServiceRef sdRef, DNSServiceFlags flags,
                      uint32_t interfaceIndex, DNSServiceErrorType errorCode,
                      const char *serviceName, const char *regtype,
                      const char *replyDomain, void *context)
{
  (void)sdRef;
  struct browse_ctx *ctx = (struct browse_ctx *)context;
  if (errorCode == kDNSServiceErr_NoError && serviceName && ctx) {
    ++ctx->seen;
    if (ctx->seen <= 4) {
      printf("  [mDNSResponder] if=%u flags=0x%x name=\"%s\" type=%s domain=%s\n",
             interfaceIndex, (unsigned)flags, serviceName,
             regtype ? regtype : ctx->regtype, replyDomain ? replyDomain : "");
    }
  }
}

static int probe_bonjour_service(const char *regtype, int timeout_ms)
{
  struct browse_ctx ctx = {regtype, 0};
  DNSServiceRef ref = NULL;
  DNSServiceErrorType err = DNSServiceBrowse(
      &ref, 0, 0, regtype, "local.", browse_cb, &ctx);
  if (err != kDNSServiceErr_NoError || !ref) {
    printf("  %-22s: DNSServiceBrowse failed (err=%d)\n", regtype, (int)err);
    return 0;
  }
  const int fd = DNSServiceRefSockFD(ref);
  if (fd >= 0) {
    for (int pass = 0; pass < 4; ++pass) {
      struct pollfd pfd = {.fd = fd, .events = POLLIN, .revents = 0};
      const int wait = (pass == 0) ? timeout_ms : 15;
      const int rc = poll(&pfd, 1, wait);
      if (rc > 0 && (pfd.revents & POLLIN)) {
        if (DNSServiceProcessResult(ref) != kDNSServiceErr_NoError) break;
      } else {
        break;
      }
    }
  }
  printf("  %-22s: browse completed (seen=%d)\n", regtype, ctx.seen);
  DNSServiceRefDeallocate(ref);
  return ctx.seen;
}

static void probe_multicast_udp_readiness(const char *ifname,
                                          unsigned int ifindex)
{
  const int sock = socket(AF_INET, SOCK_DGRAM, 0);
  if (sock < 0) {
    printf("  multicast UDP probe(%s): socket() failed errno=%d\n", ifname,
           errno);
    return;
  }
  struct sockaddr_in dst;
  memset(&dst, 0, sizeof(dst));
  dst.sin_family = AF_INET;
  dst.sin_port = htons(5353);
  inet_pton(AF_INET, "224.0.0.251", &dst.sin_addr);

  uint8_t pkt[128] = {0};
  const size_t qlen = piano_build_mdns_ptr_query(
      "_companion-link._tcp.local.", 0x5049, pkt, sizeof(pkt));
  int can_tx = 0;
  if (ifindex > 0) {
    uint32_t idx32 = (uint32_t)ifindex;
    (void)setsockopt(sock, IPPROTO_IP, IP_MULTICAST_IFINDEX, &idx32,
                     sizeof(idx32));
  }
  (void)fcntl(sock, F_SETFL, O_NONBLOCK);
  if (qlen > 0) {
    ssize_t sent = sendto(sock, pkt, qlen, 0,
                          (const struct sockaddr *)&dst, sizeof(dst));
    can_tx = (sent == (ssize_t)qlen);
    printf("  multicast UDP 224.0.0.251:5353 via %s (idx=%u): tx=%s (rc=%zd, errno=%d)\n",
           ifname, ifindex, can_tx ? "READY" : "BLOCKED", sent,
           can_tx ? 0 : errno);
  }
  close(sock);
}

static size_t upsert_en_candidate(struct piano_en_candidate *cands,
                                  size_t *count, size_t max_cands,
                                  const struct ifaddrs *ifa)
{
  if (!ifa || !ifa->ifa_name || !piano_is_en0_to_en9(ifa->ifa_name)) {
    return max_cands;
  }
  for (size_t i = 0; i < *count; ++i) {
    if (strcmp(cands[i].name, ifa->ifa_name) == 0) return i;
  }
  if (*count >= max_cands) return max_cands;
  const size_t idx = (*count)++;
  memset(&cands[idx], 0, sizeof(cands[idx]));
  snprintf(cands[idx].name, sizeof(cands[idx].name), "%s", ifa->ifa_name);
  cands[idx].ifindex = if_nametoindex(ifa->ifa_name);
  cands[idx].up = (ifa->ifa_flags & IFF_UP) != 0;
  cands[idx].running = (ifa->ifa_flags & IFF_RUNNING) != 0;
  cands[idx].multicast = (ifa->ifa_flags & IFF_MULTICAST) != 0;
  return idx;
}

static int run_macos_probe(void)
{
  printf("=== Piano Continuity, MAC Identity & Wi-Fi P2P/AWDL Diagnostic Probe ===\n");

  struct ifaddrs *iflist = NULL;
  if (getifaddrs(&iflist) != 0) {
    perror("getifaddrs");
    return 1;
  }

  struct piano_en_candidate en_cands[10];
  size_t en_count = 0;
  int has_awdl0 = 0, has_llw0 = 0, utun_count = 0;

  printf("\n[1] Network Interfaces (en0..en9/awdl*/llw*/p2p*/utun*):\n");
  for (struct ifaddrs *ifa = iflist; ifa != NULL; ifa = ifa->ifa_next) {
    const enum piano_if_class cls = piano_classify_ifname(ifa->ifa_name);
    if (cls == PIANO_IF_UNKNOWN || cls == PIANO_IF_LOOPBACK ||
        cls == PIANO_IF_BRIDGE) {
      continue;
    }
    const size_t cidx = upsert_en_candidate(
        en_cands, &en_count, sizeof(en_cands) / sizeof(en_cands[0]), ifa);

    if (cls == PIANO_IF_AWDL) {
      has_awdl0 = 1;
    } else if (cls == PIANO_IF_LLW) {
      has_llw0 = 1;
    } else if (cls == PIANO_IF_UTUN) {
      if (ifa->ifa_addr && ifa->ifa_addr->sa_family == AF_LINK) ++utun_count;
    }

    const int up = (ifa->ifa_flags & IFF_UP) != 0;
    const int run = (ifa->ifa_flags & IFF_RUNNING) != 0;
    const int mcast = (ifa->ifa_flags & IFF_MULTICAST) != 0;

    if (!ifa->ifa_addr) continue;
    if (ifa->ifa_addr->sa_family == AF_LINK) {
      const struct sockaddr_dl *sdl =
          (const struct sockaddr_dl *)ifa->ifa_addr;
      const uint8_t *mac = (const uint8_t *)LLADDR(sdl);
      if (sdl->sdl_alen == 6) {
        if (cidx < en_count) {
          en_cands[cidx].has_mac = 1;
          memcpy(en_cands[cidx].mac, mac, 6);
        }
        printf("  %-8s [%-12s] UP=%d RUN=%d MCAST=%d mac=%02x:%02x:%02x:**:**:%02x (%s)\n",
               ifa->ifa_name, piano_if_class_name(cls), up, run, mcast,
               mac[0], mac[1], mac[2], mac[5],
               piano_mac_identity_tag(mac, 1));
      } else {
        printf("  %-8s [%-12s] UP=%d RUN=%d MCAST=%d link_alen=%u\n",
               ifa->ifa_name, piano_if_class_name(cls), up, run, mcast,
               (unsigned)sdl->sdl_alen);
      }
    } else if (ifa->ifa_addr->sa_family == AF_INET) {
      char ip[INET_ADDRSTRLEN] = {0};
      const struct sockaddr_in *sin = (const struct sockaddr_in *)ifa->ifa_addr;
      inet_ntop(AF_INET, &sin->sin_addr, ip, sizeof(ip));
      printf("  %-8s [%-12s] IPv4=%s\n", ifa->ifa_name,
             piano_if_class_name(cls), ip);
    } else if (ifa->ifa_addr->sa_family == AF_INET6) {
      char ip6[INET6_ADDRSTRLEN] = {0};
      const struct sockaddr_in6 *sin6 =
          (const struct sockaddr_in6 *)ifa->ifa_addr;
      inet_ntop(AF_INET6, &sin6->sin6_addr, ip6, sizeof(ip6));
      const int ll = piano_is_ipv6_link_local(sin6->sin6_addr.s6_addr);
      printf("  %-8s [%-12s] IPv6=%s (link_local=%d scope=%u)\n",
             ifa->ifa_name, piano_if_class_name(cls), ip6, ll,
             (unsigned)sin6->sin6_scope_id);
    }
  }
  freeifaddrs(iflist);

  printf("\n[2] Dynamic SIOCGIFMEDIA Scan (all discovered en0..en9 + awdl0):\n");
  const int ioctl_sock = socket(AF_INET, SOCK_DGRAM, 0);
  if (ioctl_sock >= 0) {
    for (size_t i = 0; i < en_count; ++i) {
      struct ifmediareq ifmr;
      memset(&ifmr, 0, sizeof(ifmr));
      snprintf(ifmr.ifm_name, sizeof(ifmr.ifm_name), "%s", en_cands[i].name);
      en_cands[i].media_checked = 1;
      if (ioctl(ioctl_sock, SIOCGIFMEDIA, &ifmr) == 0) {
        char decoded[128] = {0};
        en_cands[i].media_ok = 1;
        en_cands[i].ifm_current = (uint32_t)ifmr.ifm_current;
        en_cands[i].ifm_status = (uint32_t)ifmr.ifm_status;
        en_cands[i].is_ieee80211 = piano_decode_ifm_ieee80211(
            en_cands[i].ifm_current, en_cands[i].ifm_status, decoded,
            sizeof(decoded));
        printf("  %-8s SIOCGIFMEDIA OK -> %s (is_ieee80211=%d)\n",
               en_cands[i].name, decoded, en_cands[i].is_ieee80211);
      } else {
        printf("  %-8s SIOCGIFMEDIA -> errno=%d (%s)\n", en_cands[i].name,
               errno, strerror(errno));
      }
    }
    struct ifmediareq awdl_ifmr;
    memset(&awdl_ifmr, 0, sizeof(awdl_ifmr));
    snprintf(awdl_ifmr.ifm_name, sizeof(awdl_ifmr.ifm_name), "awdl0");
    if (ioctl(ioctl_sock, SIOCGIFMEDIA, &awdl_ifmr) == 0) {
      char decoded[128] = {0};
      const int is_wifi = piano_decode_ifm_ieee80211(
          (uint32_t)awdl_ifmr.ifm_current, (uint32_t)awdl_ifmr.ifm_status,
          decoded, sizeof(decoded));
      printf("  %-8s SIOCGIFMEDIA OK -> %s (is_ieee80211=%d)\n", "awdl0",
             decoded, is_wifi);
    } else {
      printf("  %-8s SIOCGIFMEDIA -> errno=%d (%s)\n", "awdl0", errno,
             strerror(errno));
    }
    close(ioctl_sock);
  }

  const int wifi_idx = piano_select_active_wifi_en(en_cands, en_count);
  const struct piano_en_candidate *wifi_en =
      (wifi_idx >= 0) ? &en_cands[wifi_idx] : (en_count > 0 ? &en_cands[0] : NULL);
  const char *wifi_ifname =
      (wifi_idx >= 0) ? en_cands[wifi_idx].name : "NONE";
  const char *wifi_transport =
      (wifi_idx >= 0) ? piano_en_transport_tag(&en_cands[wifi_idx]) : "NONE";
  const char *wifi_mac_status =
      wifi_en ? piano_mac_identity_tag(wifi_en->mac, wifi_en->has_mac) : "ABSENT";
  printf("  Selected active Wi-Fi/Network interface: %s (transport=%s mac_status=%s)\n",
         wifi_ifname, wifi_transport, wifi_mac_status);

  printf("\n[3] HomeKit / Matter / Continuity Bonjour & mDNS Readiness:\n");
  struct stat st;
  const int mdns_up = (stat("/var/run/mDNSResponder", &st) == 0);
  printf("  /var/run/mDNSResponder: %s\n", mdns_up ? "PRESENT" : "ABSENT");
  if (wifi_en && wifi_en->ifindex > 0) {
    probe_multicast_udp_readiness(wifi_en->name, wifi_en->ifindex);
  }

  static const char *const kServices[] = {
      "_hap._tcp",
      "_matter._tcp",
      "_homekit._tcp",
      "_airplay._tcp",
      "_raop._tcp",
      "_companion-link._tcp",
      "_rdlink._tcp",
      "_airdrop._tcp",
  };
  const size_t nservices = sizeof(kServices) / sizeof(kServices[0]);
  int total_seen = 0;
  if (mdns_up) {
    for (size_t i = 0; i < nservices; ++i) {
      total_seen += probe_bonjour_service(kServices[i], 150);
    }
  }

  printf("\n[4] Summary:\n");
  printf("  wifi_if=%s wifi_transport=%s wifi_mac_status=%s en_count=%zu awdl0=%d llw0=%d utun_count=%d mdns_socket=%d bonjour_seen=%d\n",
         wifi_ifname, wifi_transport, wifi_mac_status, en_count, has_awdl0, has_llw0,
         utun_count, mdns_up, total_seen);
  return 0;
}
#endif

int main(int argc, char **argv)
{
  if (argc > 1 && strcmp(argv[1], "--self-test") == 0) {
    return run_self_test();
  }
#ifdef __APPLE__
  return run_macos_probe();
#else
  printf("piano_continuity_probe: built for non-Apple host; run with --self-test\n");
  return 0;
#endif
}
