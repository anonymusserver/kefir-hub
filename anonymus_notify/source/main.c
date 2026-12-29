// Anonymus Avisos: módulo en segundo plano que avisa en la pantalla HOME cuando
// el servidor de Anonymus OS tiene una versión más nueva que la instalada.
//
// - Lee la versión instalada de sdmc:/switch/anonymus-updater/version (primera línea).
// - Pregunta al servidor GET /os/latest.json  -> {"version": "1.6", ...}
//   (dirección en sdmc:/config/anonymus/server.txt, por defecto http://213.37.118.12:8090).
// - Si hay versión nueva, deja un aviso para Ultrahand en
//   sdmc:/config/ultrahand/notifications/anonymus.notify, que lo muestra encima de HOME o del juego.
// - Avisa una vez por encendido y por versión; vuelve a mirar cada 30 minutos.
// - Solo HTTP simple (sin TLS) para gastar muy poca memoria.

#include <switch.h>

#include <arpa/inet.h>
#include <netdb.h>
#include <netinet/in.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <unistd.h>

#define INNER_HEAP_SIZE 0x80000
#define DEFAULT_SERVER "http://213.37.118.12:8090"
#define SERVER_FILE "sdmc:/config/anonymus/server.txt"
#define VERSION_FILE "sdmc:/switch/anonymus-updater/version"
#define NOTIFY_DIR "sdmc:/config/ultrahand/notifications"
#define NOTIFY_FILE "sdmc:/config/ultrahand/notifications/anonymus.notify"

#define SEC 1000000000LL
#define FIRST_WAIT (45 * SEC)
#define RETRY_WAIT (60 * SEC)
#define CHECK_EVERY (30 * 60 * SEC)

u32 __nx_applet_type = AppletType_None;
u32 __nx_fs_num_sessions = 1;

void __libnx_initheap(void) {
    static u8 inner_heap[INNER_HEAP_SIZE];
    extern void* fake_heap_start;
    extern void* fake_heap_end;

    fake_heap_start = inner_heap;
    fake_heap_end = inner_heap + sizeof(inner_heap);
}

static bool g_fs_ready;

void __appInit(void) {
    Result rc = smInitialize();
    if (R_FAILED(rc)) {
        return;
    }

    rc = setsysInitialize();
    if (R_SUCCEEDED(rc)) {
        SetSysFirmwareVersion fw;
        if (R_SUCCEEDED(setsysGetFirmwareVersion(&fw))) {
            hosversionSet(MAKEHOSVERSION(fw.major, fw.minor, fw.micro));
        }
        setsysExit();
    }

    for (int i = 0; i < 3000; i++) {
        rc = fsInitialize();
        if (R_SUCCEEDED(rc)) {
            break;
        }
        svcSleepThread(100000000LL);
    }
    if (R_SUCCEEDED(rc)) {
        for (int i = 0; i < 3000; i++) {
            if (R_SUCCEEDED(fsdevMountSdmc())) {
                g_fs_ready = true;
                break;
            }
            svcSleepThread(100000000LL);
        }
    }
    smExit();
}

void __appExit(void) {
    if (g_fs_ready) {
        fsdevUnmountAll();
    }
    fsExit();
}

static void trim(char* s) {
    size_t n = strlen(s);
    while (n && (s[n - 1] == '\n' || s[n - 1] == '\r' || s[n - 1] == ' ' || s[n - 1] == '\t' || s[n - 1] == '/')) {
        s[--n] = '\0';
    }
}

static bool read_first_line(const char* path, char* out, size_t size) {
    FILE* f = fopen(path, "r");
    if (!f) {
        return false;
    }
    const bool ok = fgets(out, (int)size, f) != NULL;
    fclose(f);
    if (!ok) {
        out[0] = '\0';
        return false;
    }
    trim(out);
    return out[0] != '\0';
}

// "http://host:port" -> host, port
static bool parse_server(const char* url, char* host, size_t host_size, char* port, size_t port_size) {
    const char* p = url;
    if (strncmp(p, "http://", 7) != 0) {
        return false;
    }
    p += 7;
    const char* colon = strchr(p, ':');
    const char* slash = strchr(p, '/');
    const char* end = slash ? slash : p + strlen(p);
    size_t hlen;
    if (colon && colon < end) {
        hlen = (size_t)(colon - p);
        size_t plen = (size_t)(end - colon - 1);
        if (plen == 0 || plen >= port_size) {
            return false;
        }
        memcpy(port, colon + 1, plen);
        port[plen] = '\0';
    } else {
        hlen = (size_t)(end - p);
        snprintf(port, port_size, "80");
    }
    if (hlen == 0 || hlen >= host_size) {
        return false;
    }
    memcpy(host, p, hlen);
    host[hlen] = '\0';
    return true;
}

// pide /os/latest.json y saca "version"; true si lo consigue
static bool fetch_remote_version(char* out, size_t out_size, char* firmware, size_t firmware_size) {
    char url[256];
    if (!read_first_line(SERVER_FILE, url, sizeof(url)) || strncmp(url, "http://", 7) != 0) {
        snprintf(url, sizeof(url), "%s", DEFAULT_SERVER);
    }
    char host[128], port[8];
    if (!parse_server(url, host, sizeof(host), port, sizeof(port))) {
        return false;
    }

    struct addrinfo hints;
    memset(&hints, 0, sizeof(hints));
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_STREAM;
    struct addrinfo* res = NULL;
    struct in_addr ip;
    if (inet_pton(AF_INET, host, &ip) == 1) {
        hints.ai_flags = AI_NUMERICHOST;
    }
    if (getaddrinfo(host, port, &hints, &res) != 0 || !res) {
        return false;
    }

    int fd = socket(res->ai_family, res->ai_socktype, res->ai_protocol);
    if (fd < 0) {
        freeaddrinfo(res);
        return false;
    }
    struct timeval tv = {.tv_sec = 10, .tv_usec = 0};
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

    bool ok = false;
    firmware[0] = '\0';
    if (connect(fd, res->ai_addr, res->ai_addrlen) == 0) {
        char req[256];
        const int len = snprintf(req, sizeof(req),
            "GET /os/latest.json HTTP/1.0\r\nHost: %s:%s\r\nUser-Agent: AnonymusNotify\r\nConnection: close\r\n\r\n", host, port);
        if (len > 0 && send(fd, req, (size_t)len, 0) == len) {
            static char buf[4096];
            size_t total = 0;
            while (total < sizeof(buf) - 1) {
                const ssize_t n = recv(fd, buf + total, sizeof(buf) - 1 - total, 0);
                if (n <= 0) {
                    break;
                }
                total += (size_t)n;
            }
            buf[total] = '\0';

            const char* body = strstr(buf, "\r\n\r\n");
            if (body && strncmp(buf, "HTTP/1.", 7) == 0 && strncmp(buf + 9, "200", 3) == 0) {
                const char* key = strstr(body, "\"version\"");
                const char* q1 = key ? strchr(key + 9, '"') : NULL;
                const char* q2 = q1 ? strchr(q1 + 1, '"') : NULL;
                if (q1 && q2 && q2 > q1 + 1 && (size_t)(q2 - q1 - 1) < out_size) {
                    memcpy(out, q1 + 1, (size_t)(q2 - q1 - 1));
                    out[q2 - q1 - 1] = '\0';
                    ok = true;
                }
                const char* fkey = strstr(body, "\"firmware\"");
                const char* f1 = fkey ? strchr(fkey + 10, '"') : NULL;
                const char* f2 = f1 ? strchr(f1 + 1, '"') : NULL;
                if (f1 && f2 && (size_t)(f2 - f1 - 1) < firmware_size) {
                    memcpy(firmware, f1 + 1, (size_t)(f2 - f1 - 1));
                    firmware[f2 - f1 - 1] = '\0';
                }
            }
        }
    }
    close(fd);
    freeaddrinfo(res);
    return ok;
}

// true si "candidate" es más nueva que "current" (1.10 > 1.9)
static bool is_newer(const char* current, const char* candidate) {
    const char* a = current;
    const char* b = candidate;
    while (*a == 'v' || *a == 'V') a++;
    while (*b == 'v' || *b == 'V') b++;
    while (*a || *b) {
        char* ea;
        char* eb;
        const long x = strtol(a, &ea, 10);
        const long y = strtol(b, &eb, 10);
        a = ea;
        b = eb;
        if (x != y) {
            return y > x;
        }
        while (*a && *a != '.') a++;
        while (*b && *b != '.') b++;
        if (*a == '.') a++;
        if (*b == '.') b++;
    }
    return false;
}

static void write_notification(const char* installed, const char* remote, const char* firmware) {
    char current_fw[16];
    const u32 v = hosversionGet();
    snprintf(current_fw, sizeof(current_fw), "%u.%u.%u", (unsigned)HOSVER_MAJOR(v), (unsigned)HOSVER_MINOR(v), (unsigned)HOSVER_MICRO(v));
    const bool with_fw = firmware[0] && is_newer(current_fw, firmware);
    mkdir("sdmc:/config", 0777);
    mkdir("sdmc:/config/ultrahand", 0777);
    mkdir(NOTIFY_DIR, 0777);
    FILE* f = fopen(NOTIFY_FILE, "w");
    if (!f) {
        return;
    }
    if (with_fw) {
        fprintf(f,
            "{\"text\":\"Tienes 2 actualizaciones pendientes: Anonymus OS %s y firmware %s. Abre Anonymus Hub.\","
            "\"duration\":30000,\"title\":\"Anonymus OS\",\"priority\":20}\n",
            remote, firmware);
    } else {
        fprintf(f,
            "{\"text\":\"Nueva version de Anonymus OS: %s (tienes %s). Abre Anonymus Hub para actualizar.\","
            "\"duration\":30000,\"title\":\"Anonymus OS\",\"priority\":20}\n",
            remote, installed);
    }
    fclose(f);
}

static bool is_online(void) {
    NifmInternetConnectionType type;
    u32 strength = 0;
    NifmInternetConnectionStatus status;
    if (R_FAILED(nifmGetInternetConnectionStatus(&type, &strength, &status))) {
        return false;
    }
    return status == NifmInternetConnectionStatus_Connected;
}

int main(int argc, char* argv[]) {
    if (!g_fs_ready) {
        return 0;
    }

    char installed[64];
    if (!read_first_line(VERSION_FILE, installed, sizeof(installed))) {
        return 0; // no es Anonymus OS: no hace nada
    }

    // dejar que el sistema termine de arrancar y conecte el Wi-Fi
    svcSleepThread(FIRST_WAIT);

    Result rc = 1;
    for (int i = 0; i < 600 && R_FAILED(rc); i++) {
        rc = smInitialize();
        if (R_SUCCEEDED(rc)) {
            rc = nifmInitialize(NifmServiceType_User);
            if (R_SUCCEEDED(rc)) {
                static const SocketInitConfig cfg = {
                    .tcp_tx_buf_size = 0x1000,
                    .tcp_rx_buf_size = 0x2000,
                    .tcp_tx_buf_max_size = 0x2000,
                    .tcp_rx_buf_max_size = 0x4000,
                    .udp_tx_buf_size = 0x800,
                    .udp_rx_buf_size = 0x800,
                    .sb_efficiency = 1,
                    .num_bsd_sessions = 1,
                    .bsd_service_type = BsdServiceType_Auto,
                };
                rc = socketInitialize(&cfg);
                if (R_FAILED(rc)) {
                    nifmExit();
                }
            }
            if (R_FAILED(rc)) {
                smExit(); // si todo fue bien, sm queda abierto para DNS
            }
        }
        if (R_FAILED(rc)) {
            svcSleepThread(SEC);
        }
    }
    if (R_FAILED(rc)) {
        return 0;
    }

    char notified[64] = "";
    while (true) {
        s64 wait = CHECK_EVERY;
        if (!is_online()) {
            wait = RETRY_WAIT;
        } else {
            char remote[64];
            char firmware[16];
            if (!fetch_remote_version(remote, sizeof(remote), firmware, sizeof(firmware))) {
                wait = RETRY_WAIT * 5;
            } else {
                // la versión instalada puede cambiar sin reiniciar el módulo: se relee siempre
                read_first_line(VERSION_FILE, installed, sizeof(installed));
                if (is_newer(installed, remote) && strcmp(notified, remote) != 0) {
                    write_notification(installed, remote, firmware);
                    snprintf(notified, sizeof(notified), "%s", remote);
                }
            }
        }
        svcSleepThread(wait);
    }

    socketExit();
    nifmExit();
    return 0;
}
