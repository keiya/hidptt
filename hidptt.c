#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <glob.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/stat.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <stdint.h>
#include <time.h>
#include <poll.h>
#include <errno.h>
#include <signal.h>

// -- Karabiner-VirtualHIDDevice protocol (v6.8.0, protocol version 5) --

#define PROTO_VER       5
#define MAGIC_C         0x63
#define MAGIC_P         0x70
#define BUF_SIZE        1024

// Request types
#define REQ_KB_INIT     1
#define REQ_KB_TERMINATE 2
#define REQ_POST_KB     7

// Response types
#define RESP_KB_READY   4

// Socket path patterns
#define SERVER_GLOB "/Library/Application Support/org.pqrs/tmp/rootonly/vhidd_server/*.sock"
#define CLIENT_DIR  "/Library/Application Support/org.pqrs/tmp/rootonly/vhidd_client"

// HID Usage ID for Keyboard F12
#define USAGE_F12 0x45

// TCP server config
#define TCP_PORT 49820
#define TCP_ADDR "127.0.0.1"
#define MAX_CLIENTS 8
#define CMD_BUF_SIZE 64

// -- message builders --

// pqrs::local_datagram message types
#define LDG_USER_DATA 0x01

static size_t build_header(uint8_t *buf, uint8_t request) {
    buf[0] = LDG_USER_DATA;  // local_datagram framing: user_data
    buf[1] = MAGIC_C;
    buf[2] = MAGIC_P;
    uint16_t ver = PROTO_VER;
    memcpy(&buf[3], &ver, 2);
    buf[5] = request;
    return 6;
}

// virtual_hid_keyboard_parameters: 3 x uint64_t = 24 bytes
static size_t build_kb_init(uint8_t *buf) {
    size_t off = build_header(buf, REQ_KB_INIT);
    uint64_t vendor  = 0x16c0;
    uint64_t product = 0x27db;
    uint64_t country = 0;
    memcpy(&buf[off], &vendor, 8);   off += 8;
    memcpy(&buf[off], &product, 8);  off += 8;
    memcpy(&buf[off], &country, 8);  off += 8;
    return off; // 30
}

// keyboard_input: report_id(1) + modifiers(1) + reserved(1) + keys(32 x uint16_t = 64) = 67 bytes
static size_t build_kb_report(uint8_t *buf, uint8_t mods, const uint16_t *keys, int nkeys) {
    size_t off = build_header(buf, REQ_POST_KB);
    buf[off++] = 0x01;  // report_id
    buf[off++] = mods;  // modifiers
    buf[off++] = 0x00;  // reserved
    // 32 key slots
    memset(&buf[off], 0, 64);
    for (int i = 0; i < nkeys && i < 32; i++) {
        memcpy(&buf[off + i * 2], &keys[i], 2);
    }
    off += 64;
    return off; // 73
}

// -- socket helpers --

static int find_server_socket(char *path, size_t pathlen) {
    glob_t g;
    if (glob(SERVER_GLOB, 0, NULL, &g) != 0 || g.gl_pathc == 0) {
        fprintf(stderr, "No Karabiner VirtualHIDDevice daemon socket found.\n");
        fprintf(stderr, "Check: is Karabiner-Elements running?\n");
        return -1;
    }
    // Pick the last (most recent) socket
    strncpy(path, g.gl_pathv[g.gl_pathc - 1], pathlen - 1);
    path[pathlen - 1] = 0;
    globfree(&g);
    return 0;
}

static int create_client_socket(char *client_path, size_t pathlen) {
    // Ensure client directory exists
    mkdir(CLIENT_DIR, 0700);

    // Generate unique client socket path
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    uint64_t ns = (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
    snprintf(client_path, pathlen, "%s/%llx.sock", CLIENT_DIR, (unsigned long long)ns);

    int fd = socket(AF_UNIX, SOCK_DGRAM, 0);
    if (fd < 0) {
        perror("socket");
        return -1;
    }

    // Bind to client path (no connect — accept from any sender)
    unlink(client_path);
    struct sockaddr_un addr = {0};
    addr.sun_family = AF_UNIX;
    strncpy(addr.sun_path, client_path, sizeof(addr.sun_path) - 1);

    if (bind(fd, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        perror("bind");
        close(fd);
        return -1;
    }

    return fd;
}

static ssize_t send_to(int fd, const char *server_path, const uint8_t *data, size_t len) {
    struct sockaddr_un addr = {0};
    addr.sun_family = AF_UNIX;
    strncpy(addr.sun_path, server_path, sizeof(addr.sun_path) - 1);
    return sendto(fd, data, len, 0, (struct sockaddr *)&addr, sizeof(addr));
}

// Wait for a specific response, dumping all received messages
static int wait_response(int fd, uint8_t resp_type, int timeout_ms) {
    struct pollfd pfd = { .fd = fd, .events = POLLIN };
    int elapsed = 0;
    while (elapsed < timeout_ms) {
        int rc = poll(&pfd, 1, 200);
        if (rc > 0) {
            uint8_t rbuf[BUF_SIZE];
            struct sockaddr_un from = {0};
            socklen_t fromlen = sizeof(from);
            ssize_t n = recvfrom(fd, rbuf, sizeof(rbuf), 0,
                                 (struct sockaddr *)&from, &fromlen);
            fprintf(stderr, "  recv %zd bytes from [%s]:", n, from.sun_path);
            for (ssize_t i = 0; i < n && i < 32; i++)
                fprintf(stderr, " %02x", rbuf[i]);
            fprintf(stderr, "\n");

            // Response: [local_datagram_type=0x01] [response_enum] [bool_value]
            if (n >= 3 && rbuf[0] == LDG_USER_DATA) {
                if (rbuf[1] == resp_type && rbuf[2] == 1) {
                    return 1;  // got the response we wanted
                }
            }
        } else if (rc == 0) {
            // poll timeout, no data
        } else {
            perror("  poll");
        }
        elapsed += 200;
    }
    return -1; // timeout
}

// -- TCP server --

static int create_tcp_server(void) {
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) {
        perror("tcp socket");
        return -1;
    }

    int opt = 1;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));

    struct sockaddr_in addr = {0};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(TCP_PORT);
    inet_pton(AF_INET, TCP_ADDR, &addr.sin_addr);

    if (bind(fd, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        perror("tcp bind");
        close(fd);
        return -1;
    }

    if (listen(fd, 4) < 0) {
        perror("tcp listen");
        close(fd);
        return -1;
    }

    return fd;
}

// Send key down with specified modifier and key code
static void send_key_down(int karabiner_fd, const char *server_path,
                          uint8_t mods, uint16_t key) {
    uint8_t msg[BUF_SIZE];
    uint16_t keys[] = { key };
    size_t len = build_kb_report(msg, mods, keys, 1);
    send_to(karabiner_fd, server_path, msg, len);
    fprintf(stderr, "key down (mod=0x%02x key=0x%04x)\n", mods, key);
}

// Send key up (empty report = all keys released)
static void send_key_up(int karabiner_fd, const char *server_path) {
    uint8_t msg[BUF_SIZE];
    size_t len = build_kb_report(msg, 0, NULL, 0);
    send_to(karabiner_fd, server_path, msg, len);
    fprintf(stderr, "key up\n");
}

static volatile sig_atomic_t g_running = 1;

static void handle_signal(int sig) {
    (void)sig;
    g_running = 0;
}

// Per-client state
typedef struct {
    int fd;
    char buf[CMD_BUF_SIZE];
    int buf_len;
} client_t;

// Process buffered data, execute complete commands (line-delimited)
static void process_client(client_t *c, int karabiner_fd, const char *server_path) {
    while (1) {
        // Find newline in buffer
        char *nl = memchr(c->buf, '\n', c->buf_len);
        if (!nl) break;

        int cmd_len = (int)(nl - c->buf);
        // Strip trailing \r if present
        int end = cmd_len;
        if (end > 0 && c->buf[end - 1] == '\r') end--;

        // Null-terminate for parsing
        char saved = c->buf[end];
        c->buf[end] = '\0';

        if (strncmp(c->buf, "down", 4) == 0) {
            uint8_t mods = 0;
            uint16_t key = USAGE_F12;  // default
            // Parse: "down" | "down KEY" | "down MOD KEY"
            char *args = c->buf + 4;
            if (*args == ' ') {
                unsigned int a, b;
                int n = sscanf(args, " %x %x", &a, &b);
                if (n == 2) {
                    mods = (uint8_t)a;
                    key = (uint16_t)b;
                } else if (n == 1) {
                    key = (uint16_t)a;
                }
            }
            send_key_down(karabiner_fd, server_path, mods, key);
        } else if (strncmp(c->buf, "up", 2) == 0 && (end == 2 || c->buf[2] == ' ')) {
            send_key_up(karabiner_fd, server_path);
        } else {
            fprintf(stderr, "Unknown command: '%s'\n", c->buf);
        }

        c->buf[end] = saved;

        // Shift remaining data
        int consumed = cmd_len + 1;
        c->buf_len -= consumed;
        if (c->buf_len > 0)
            memmove(c->buf, c->buf + consumed, c->buf_len);
    }
}

int main(void) {
    if (getuid() != 0) {
        fprintf(stderr, "Usage: sudo ./hidptt\n");
        return 1;
    }

    signal(SIGINT, handle_signal);
    signal(SIGTERM, handle_signal);
    signal(SIGPIPE, SIG_IGN);

    // Find Karabiner daemon socket
    char server_path[512];
    if (find_server_socket(server_path, sizeof(server_path)) < 0) {
        return 1;
    }
    fprintf(stderr, "Daemon socket: %s\n", server_path);

    // Create client socket (bind only, no connect — accept from any)
    char client_path[512];
    int karabiner_fd = create_client_socket(client_path, sizeof(client_path));
    if (karabiner_fd < 0) return 1;
    fprintf(stderr, "Client socket: %s\n", client_path);

    // Initialize virtual keyboard
    uint8_t msg[BUF_SIZE];
    size_t len = build_kb_init(msg);
    ssize_t sent = send_to(karabiner_fd, server_path, msg, len);
    if (sent < 0) {
        perror("send (kb_init)");
        close(karabiner_fd);
        unlink(client_path);
        return 1;
    }
    fprintf(stderr, "Sent keyboard_initialize (%zd bytes), waiting for ready...\n", sent);

    // Wait for virtual_hid_keyboard_ready
    int ready = wait_response(karabiner_fd, RESP_KB_READY, 15000);
    if (ready != 1) {
        fprintf(stderr, "Keyboard not ready (got %d). Is the Karabiner driver active?\n", ready);
        close(karabiner_fd);
        unlink(client_path);
        return 1;
    }
    fprintf(stderr, "Virtual keyboard ready.\n");

    // Create TCP server
    int tcp_fd = create_tcp_server();
    if (tcp_fd < 0) {
        close(karabiner_fd);
        unlink(client_path);
        return 1;
    }
    fprintf(stderr, "Listening on %s:%d\n", TCP_ADDR, TCP_PORT);

    // Main event loop
    client_t clients[MAX_CLIENTS];
    int nclients = 0;
    memset(clients, 0, sizeof(clients));

    while (g_running) {
        // Build poll set: [tcp_listen, karabiner, clients...]
        struct pollfd pfds[2 + MAX_CLIENTS];
        int npfds = 0;

        pfds[npfds].fd = tcp_fd;
        pfds[npfds].events = POLLIN;
        npfds++;

        pfds[npfds].fd = karabiner_fd;
        pfds[npfds].events = POLLIN;
        npfds++;

        for (int i = 0; i < nclients; i++) {
            pfds[npfds].fd = clients[i].fd;
            pfds[npfds].events = POLLIN;
            npfds++;
        }

        int rc = poll(pfds, npfds, 1000);
        if (rc < 0) {
            if (errno == EINTR) continue;
            perror("poll");
            break;
        }
        if (rc == 0) continue;

        // Check TCP listener for new connections
        if (pfds[0].revents & POLLIN) {
            struct sockaddr_in peer;
            socklen_t peerlen = sizeof(peer);
            int cfd = accept(tcp_fd, (struct sockaddr *)&peer, &peerlen);
            if (cfd >= 0) {
                if (nclients < MAX_CLIENTS) {
                    clients[nclients].fd = cfd;
                    clients[nclients].buf_len = 0;
                    nclients++;
                    fprintf(stderr, "Client connected (fd=%d, total=%d)\n", cfd, nclients);
                } else {
                    fprintf(stderr, "Max clients reached, rejecting\n");
                    close(cfd);
                }
            }
        }

        // Check Karabiner socket (drain any messages)
        if (pfds[1].revents & POLLIN) {
            uint8_t rbuf[BUF_SIZE];
            recvfrom(karabiner_fd, rbuf, sizeof(rbuf), 0, NULL, NULL);
        }

        // Check client sockets
        for (int i = 0; i < nclients; i++) {
            if (pfds[2 + i].revents & (POLLIN | POLLHUP | POLLERR)) {
                ssize_t n = read(clients[i].fd, clients[i].buf + clients[i].buf_len,
                                 CMD_BUF_SIZE - clients[i].buf_len - 1);
                if (n <= 0) {
                    // Client disconnected
                    fprintf(stderr, "Client disconnected (fd=%d)\n", clients[i].fd);
                    close(clients[i].fd);
                    clients[i] = clients[nclients - 1];
                    nclients--;
                    i--;
                    continue;
                }
                clients[i].buf_len += n;
                process_client(&clients[i], karabiner_fd, server_path);
            }
        }
    }

    fprintf(stderr, "\nShutting down...\n");

    // Close all client connections
    for (int i = 0; i < nclients; i++)
        close(clients[i].fd);

    close(tcp_fd);
    close(karabiner_fd);
    unlink(client_path);
    return 0;
}
