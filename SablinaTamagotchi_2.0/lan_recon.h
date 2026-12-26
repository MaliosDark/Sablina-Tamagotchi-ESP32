#pragma once
// Sablina's LAN recon + safe vulnerability confirmation, done on-device.
// Authorized use only: audits the owner's OWN internal network.
// Non-blocking, tick-driven (one probe per tick) so it never freezes the UI.
// It only CONFIRMS exposure (reachable risky service, unauth admin page,
// grabbed banner). It never exploits, logs in, or pivots.

#include <WiFi.h>
#include <WiFiClient.h>
#include <string.h>

#define LAN_MAX_HOSTS      32     // live hosts we remember
#define LAN_PROBE_TIMEOUT  80     // ms per TCP connect (low so UI loop stays responsive)
#define LAN_HOST_PORTS     3      // liveness ports probed per host

// Ports we care about (liveness first three, then the full sweep)
static const uint16_t LAN_PORTS[] = {
    80, 443, 22,            // liveness + web/ssh
    23, 21, 445, 139, 3389, // telnet, ftp, smb, rdp
    8080, 8443, 1900, 53,   // alt-web, upnp, dns
    25, 3306, 5000, 62078   // smtp, mysql, upnp/airplay, iphone-sync
};
#define LAN_NUM_PORTS (sizeof(LAN_PORTS)/sizeof(LAN_PORTS[0]))

// Risk flags per host (bitmask)
enum {
    LANV_TELNET   = 1 << 0,  // 23 open: cleartext admin
    LANV_FTP      = 1 << 1,  // 21 open: often cleartext
    LANV_SMB      = 1 << 2,  // 139/445 open: file sharing exposed
    LANV_RDP      = 1 << 3,  // 3389 open
    LANV_UPNP     = 1 << 4,  // 1900 open
    LANV_WEBADMIN = 1 << 5,  // gateway web admin reachable
    LANV_UNAUTH   = 1 << 6,  // web page served content without auth (200, no 401)
};

struct LanHost {
    uint8_t  lastOctet;      // host part (assumes /24)
    uint32_t openMask;       // bit i set => LAN_PORTS[i] open
    uint16_t vulnFlags;      // LANV_*
    char     banner[40];     // first banner/title grabbed, trimmed
};

enum LanReconMode { LAN_IDLE = 0, LAN_DISCOVER, LAN_PORTSCAN, LAN_CONFIRM, LAN_DONE };

class LanRecon {
public:
    LanReconMode mode = LAN_IDLE;
    LanHost  hosts[LAN_MAX_HOSTS];
    int      hostCount = 0;
    uint8_t  gatewayOctet = 1;
    uint32_t net = 0;        // network base (host part zeroed)
    bool     reportReady = false;

    bool busy() const { return mode != LAN_IDLE && mode != LAN_DONE; }

    void start() {
        if (WiFi.status() != WL_CONNECTED) return;
        IPAddress ip = WiFi.localIP();
        IPAddress gw = WiFi.gatewayIP();
        net = ((uint32_t)ip) & 0x00FFFFFF;   // keep first 3 octets (little-endian IPAddress)
        gatewayOctet = gw[3];
        hostCount = 0;
        _scanOctet = 1;
        _portIdx = 0;
        _hostIdx = 0;
        _livePort = 0;
        reportReady = false;
        mode = LAN_DISCOVER;
    }

    void stop() { mode = LAN_IDLE; }

    // Call often from loop(); does at most one TCP probe per call.
    void tick() {
        if (mode == LAN_IDLE || mode == LAN_DONE) return;
        if (WiFi.status() != WL_CONNECTED) { mode = LAN_IDLE; return; }

        if (mode == LAN_DISCOVER) {
            if (_scanOctet > 254) { _hostIdx = 0; _portIdx = LAN_HOST_PORTS; mode = LAN_PORTSCAN; return; }
            uint8_t oct = _scanOctet;
            if (oct == (uint8_t)(WiFi.localIP()[3])) { _scanOctet++; _livePort = 0; return; }  // skip self
            // liveness: ONE port probe per tick so the UI loop never stalls more
            // than a single connect timeout. Spread the LAN_HOST_PORTS checks over
            // consecutive ticks instead of a blocking for-loop.
            if (_probe(oct, LAN_PORTS[_livePort], nullptr, 0)) {
                if (hostCount < LAN_MAX_HOSTS) {
                    LanHost& h = hosts[hostCount++];
                    memset(&h, 0, sizeof(h));
                    h.lastOctet = oct;
                }
                _scanOctet++; _livePort = 0;   // alive, go to next host
                return;
            }
            if (++_livePort >= LAN_HOST_PORTS) { _scanOctet++; _livePort = 0; }  // dead, next host
            return;
        }

        if (mode == LAN_PORTSCAN) {
            if (_hostIdx >= hostCount) { _hostIdx = 0; mode = LAN_CONFIRM; return; }
            LanHost& h = hosts[_hostIdx];
            if (_portIdx >= (int)LAN_NUM_PORTS) { _portIdx = 0; _hostIdx++; return; }
            uint16_t port = LAN_PORTS[_portIdx];
            char banner[40] = {0};
            if (_probe(h.lastOctet, port, banner, sizeof(banner))) {
                h.openMask |= (1UL << _portIdx);
                if (banner[0] && !h.banner[0]) strlcpy(h.banner, banner, sizeof(h.banner));
                _flagPort(h, port);
            }
            _portIdx++;
            return;
        }

        if (mode == LAN_CONFIRM) {
            // Safe confirmation pass: for hosts with a web port, check the
            // gateway admin page and whether content is served without auth.
            if (_hostIdx >= hostCount) { reportReady = true; mode = LAN_DONE; return; }
            LanHost& h = hosts[_hostIdx];
            bool hasWeb = (h.openMask & 1UL) || (_portOpen(h, 8080)) || (_portOpen(h, 443));
            if (hasWeb) {
                uint16_t port = (h.openMask & 1UL) ? 80 : (_portOpen(h, 8080) ? 8080 : 443);
                int code = _httpStatus(h.lastOctet, port);
                if (h.lastOctet == gatewayOctet) h.vulnFlags |= LANV_WEBADMIN;
                if (code == 200) h.vulnFlags |= LANV_UNAUTH;   // served without 401/403
            }
            _hostIdx++;
            return;
        }
    }

    // Build a short human report (also fine for Telegram). Returns chars written.
    int report(char* out, size_t outLen) {
        if (!out || outLen == 0) return 0;
        int n = snprintf(out, outLen, "LAN recon: %d live host(s)\n", hostCount);
        for (int i = 0; i < hostCount && n < (int)outLen - 1; i++) {
            LanHost& h = hosts[i];
            n += snprintf(out + n, outLen - n, "x.x.x.%u:", h.lastOctet);
            for (int p = 0; p < (int)LAN_NUM_PORTS && n < (int)outLen - 1; p++)
                if (h.openMask & (1UL << p))
                    n += snprintf(out + n, outLen - n, " %u", LAN_PORTS[p]);
            if (h.vulnFlags) n += snprintf(out + n, outLen - n, "  [%s]", _flagStr(h.vulnFlags));
            if (h.banner[0]) n += snprintf(out + n, outLen - n, " \"%s\"", h.banner);
            n += snprintf(out + n, outLen - n, "\n");
        }
        return n;
    }

    // Was a host with this last octet found alive in the current results?
    bool octetAlive(uint8_t oct) const {
        if (oct == 0) return false;
        for (int i = 0; i < hostCount; i++) if (hosts[i].lastOctet == oct) return true;
        return false;
    }

    // Count of hosts carrying any risk flag (for her to talk about / alert).
    int vulnHostCount() const {
        int c = 0;
        for (int i = 0; i < hostCount; i++) if (hosts[i].vulnFlags) c++;
        return c;
    }

private:
    int _scanOctet = 1, _portIdx = 0, _hostIdx = 0, _livePort = 0;

    IPAddress _ip(uint8_t oct) {
        uint32_t v = net | ((uint32_t)oct << 24);  // IPAddress is little-endian
        return IPAddress(v);
    }

    bool _portOpen(const LanHost& h, uint16_t port) {
        for (int p = 0; p < (int)LAN_NUM_PORTS; p++)
            if (LAN_PORTS[p] == port) return (h.openMask & (1UL << p));
        return false;
    }

    // One TCP connect; optionally read a small banner. True if port is open.
    bool _probe(uint8_t oct, uint16_t port, char* banner, size_t bl) {
        WiFiClient c;
        c.setTimeout(1);
        if (!c.connect(_ip(oct), port, LAN_PROBE_TIMEOUT)) return false;
        if (banner && bl > 1) {
            // Nudge chatty services (HTTP) then read whatever comes quickly.
            if (port == 80 || port == 8080 || port == 443)
                c.print("HEAD / HTTP/1.0\r\n\r\n");
            unsigned long t0 = millis();
            size_t i = 0;
            while (millis() - t0 < 200 && i < bl - 1) {
                while (c.available() && i < bl - 1) {
                    char ch = (char)c.read();
                    if (ch == '\r' || ch == '\n') { if (i) goto done; else continue; }
                    if (ch >= 32 && ch < 127) banner[i++] = ch;
                }
                delay(5);
            }
done:       banner[i] = '\0';
        }
        c.stop();
        return true;
    }

    // Returns HTTP status code of GET / (0 on failure). Safe, unauthenticated.
    int _httpStatus(uint8_t oct, uint16_t port) {
        WiFiClient c;
        if (!c.connect(_ip(oct), port, LAN_PROBE_TIMEOUT)) return 0;
        c.print("GET / HTTP/1.0\r\nHost: dev\r\nConnection: close\r\n\r\n");
        unsigned long t0 = millis();
        char line[32]; size_t i = 0; int code = 0;
        while (millis() - t0 < 400 && i < sizeof(line) - 1) {
            while (c.available() && i < sizeof(line) - 1) {
                char ch = (char)c.read();
                if (ch == '\n') goto parse;
                line[i++] = ch;
            }
            delay(5);
        }
parse:  line[i] = '\0';
        // "HTTP/1.x CODE ..."
        char* sp = strchr(line, ' ');
        if (sp) code = atoi(sp + 1);
        c.stop();
        return code;
    }

    void _flagPort(LanHost& h, uint16_t port) {
        switch (port) {
            case 23:  h.vulnFlags |= LANV_TELNET; break;
            case 21:  h.vulnFlags |= LANV_FTP;    break;
            case 445:
            case 139: h.vulnFlags |= LANV_SMB;    break;
            case 3389:h.vulnFlags |= LANV_RDP;    break;
            case 1900:h.vulnFlags |= LANV_UPNP;   break;
        }
    }

    const char* _flagStr(uint16_t f) {
        static char s[64]; s[0] = '\0';
        if (f & LANV_TELNET)   strlcat(s, "telnet ",  sizeof(s));
        if (f & LANV_FTP)      strlcat(s, "ftp ",     sizeof(s));
        if (f & LANV_SMB)      strlcat(s, "smb ",      sizeof(s));
        if (f & LANV_RDP)      strlcat(s, "rdp ",      sizeof(s));
        if (f & LANV_UPNP)     strlcat(s, "upnp ",     sizeof(s));
        if (f & LANV_WEBADMIN) strlcat(s, "web-admin ",sizeof(s));
        if (f & LANV_UNAUTH)   strlcat(s, "unauth ",   sizeof(s));
        return s;
    }
};
