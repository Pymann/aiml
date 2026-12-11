/* SSH client (spec/32_6) — binding to libssh.
 *
 * Deliberately NO protocol implementation of our own (unlike WebSockets,
 * spec/32_4): authentication secrets and the host identity travel over this
 * connection.  Writing key exchange, cipher negotiation and host key
 * handling ourselves would mean turning every bug in it into a
 * security bug.
 *
 * Two things in the interface look unusual and are intentional:
 *   - Host verification is a SEPARATE step (accept_host).  An unverified
 *     session refuses every authentication — there is no switch that
 *     skips this, and no default that silently accepts.
 *   - stdin is writable.  A sudo password must not be in argv
 *     (cosmos doc/spec/94 §94.3 S3), so it has to go over the channel.
 */

#include <array>
#include "ssh_runtime.h"
#include "rt_libc.h"  // C library access goes through aiml::rt
#include "string_runtime.h"
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstddef>
#include <string>

#if !defined(__EMSCRIPTEN__) && !defined(__ANDROID__)

#include <libssh/libssh.h>
#include <libssh/server.h>

#include <pthread.h>
#include <poll.h>
#include <unistd.h>
#include <sys/wait.h>
#include <sys/socket.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <arpa/inet.h>

/* RC-managed copy (spec/61) — NOT strdup: the returned string carries
 * the aiml refcount header, so that the receiving local frees it correctly.
 * A pointer to internal state would be doubly wrong here: read_out and
 * read_err would otherwise share a buffer, and the second call would overwrite
 * what the result of the first still points to (exactly the bug that made stdout
 * appear swapped with stderr). */

namespace {

struct AimlSshSession {
    ssh_session  s        = nullptr;
    bool         verified = false;
    std::string  fp;        /* Fingerprint, einmal ermittelt */
    std::string  err;
};

/* The channel buffers ITSELF.  Reason: `exit_code` is only known after the other
 * side's EOF, and until then output may still be on its way.  Without
 * a buffer of its own exit_code would either have to lie (-1 despite a finished command)
 * or discard unread output.  This way it pumps into the buffers and loses
 * nothing. */
struct AimlSshChannel {
    ssh_channel      c     = nullptr;
    AimlSshSession*  owner = nullptr;
    std::string out_buf;
    std::string err_buf;
    bool             eof_seen = false;
    int32_t              status   = -1;
};

struct AimlSshTestServer {
    ssh_bind     b = nullptr;
    std::string user;
    std::string pass;
    std::string fp;
    int32_t          port = 0;
    volatile int32_t running = 0;
    pthread_t    tid{};
};

/* thread_handle layout as in http_runtime.cpp — `.join` expects exactly that. */
struct ThreadHandle { int64_t tid; int8_t joined; int8_t detached; };

/* Queried once instead of per data block (AIML_SSH_TRACE=1).  During the
 * build the trace showed three bugs that all looked the same from outside — a hang —
 * and therefore stays in. */
bool trace_on() {
    static const bool on = getenv("AIML_SSH_TRACE") != nullptr;
    return on;
}

void note_err(AimlSshSession* sess) {
    if (sess != nullptr && !(sess->s == nullptr)) {
        const char* const m = ssh_get_error(sess->s);
        sess->err = m != nullptr ? m : "";
    }
}

/* Reads what is available right now into the buffers.  timeout_ms applies per stream. */
void pump(AimlSshChannel* ch, int32_t timeout_ms) {
    if (ch != nullptr && !(ch->c == nullptr)) {
        std::array<char, 16384> buf{};
        for (int32_t stream = 0; stream < 2; stream++) {
            for (;;) {
                const int32_t avail = ssh_channel_poll_timeout(ch->c, stream == 0 ? timeout_ms : 0, stream);
                if (avail == SSH_EOF) { ch->eof_seen = true; break; }
                if (avail <= 0) { break; }
                const int32_t want = avail > static_cast<int>(sizeof(buf)) ? static_cast<int>(sizeof(buf)) : avail;
                const int32_t got = ssh_channel_read(ch->c, buf.data(), static_cast<uint32_t>(want), stream);
                if (got <= 0) { break; }
                (stream == 0 ? ch->out_buf : ch->err_buf).append(buf.data(), static_cast<size_t>(got));
                if (trace_on()) {
                    aiml::rt::err_print("[ssh-cli] pump stream=%d got=%d\n", stream, got);
                }
            }
        }
        if (ssh_channel_is_eof(ch->c) != 0) { ch->eof_seen = true; }
    }
}

std::string take(std::string& from, int32_t max_bytes) {
    std::string ret_val = std::string();
    if (!(max_bytes <= 0) && !from.empty()) {
        const size_t n = static_cast<size_t>(max_bytes) < from.size() ? static_cast<size_t>(max_bytes) : from.size();
        std::string out = from.substr(0, n);
        from.erase(0, n);
        ret_val = out;
    }
    return ret_val;
}

/* The child's stdin, stdout and stderr onto the pipes; false when a dup2 fails. */
bool redirect_std(int32_t in_fd, int32_t out_fd, int32_t err_fd) {
    bool ok = dup2(in_fd, 0) >= 0;
    if (ok) { ok = dup2(out_fd, 1) >= 0; }
    if (ok) { ok = dup2(err_fd, 2) >= 0; }
    return ok;
}

/* ── Test server: run a command and relay it ─────────────────────────────────
 * Separate pipes for stdout/stderr (the separation is a promise of the
 * interface), and the channel input is passed on to the child's stdin
 * — otherwise `write`/`send_eof` could not be tested. */
void relay_command(ssh_channel chan, const char* cmd) {
    if (chan != nullptr && cmd != nullptr) {
        std::array<int32_t, 2> in_p{};
        std::array<int32_t, 2> out_p{};
        std::array<int32_t, 2> err_p{};
        bool piped = pipe(in_p.data()) == 0;
        if (piped) { piped = pipe(out_p.data()) == 0; }
        if (piped) { piped = pipe(err_p.data()) == 0; }
        if (piped) {

            const pid_t pid = fork();
            if (!(pid < 0)) {
                if (pid == 0) {
                    if (!redirect_std(in_p[0], out_p[1], err_p[1])) { _exit(127); }
                    static_cast<void>(close(in_p[0])); static_cast<void>(close(in_p[1]));
                    static_cast<void>(close(out_p[0])); static_cast<void>(close(out_p[1]));
                    static_cast<void>(close(err_p[0])); static_cast<void>(close(err_p[1]));
                    static_cast<void>(execl("/bin/sh", "sh", "-c", cmd, static_cast<char*>(nullptr)));
                    _exit(127);
                }
                static_cast<void>(close(in_p[0])); static_cast<void>(close(out_p[1])); static_cast<void>(close(err_p[1]));

                bool child_in_open = true;
                bool reaped = false;
                int32_t  st = 0;
                std::array<char, 16384> buf{};
                for (;;) {
                    /* Kanal → Kind */
                    const int32_t cin = ssh_channel_poll_timeout(chan, 20, 0);
                    if (cin == SSH_EOF) {
                        if (child_in_open) { static_cast<void>(close(in_p[1])); child_in_open = false; }
                    } else if (cin > 0) {
                        const int32_t want = cin > static_cast<int>(sizeof(buf)) ? static_cast<int>(sizeof(buf)) : cin;
                        const int32_t got = ssh_channel_read(chan, buf.data(), static_cast<uint32_t>(want), 0);
                        if (got > 0 && child_in_open) {
                            ssize_t off = 0;
                            while (off < got) {
                                const ssize_t w = write(in_p[1], &buf[off], static_cast<size_t>((got - off)));
                                if (w <= 0) { break; }
                                off += w;
                            }
                        }
                    } else {
                        // No other case.
                    }

                    /* Kind → Kanal */
                    std::array<struct pollfd, 2> pfd = {{{out_p[0], POLLIN, 0}, {err_p[0], POLLIN, 0}}};
                    const int32_t pr = poll(pfd.data(), 2, 20);
                    bool any = false;
                    if (pr > 0) {
                        for (int32_t i = 0; i < 2; i++) {
                            if (!((pfd[i].revents & (POLLIN | POLLHUP)) != 0)) { continue; }
                            const ssize_t n = read(i == 0 ? out_p[0] : err_p[0], buf.data(), sizeof buf);
                            if (n > 0) {
                                any = true;
                                const int32_t w = (i == 0) ? ssh_channel_write(chan, buf.data(), static_cast<uint32_t>(n))
                                                 : ssh_channel_write_stderr(chan, buf.data(), static_cast<uint32_t>(n));
                                if (trace_on()) {
                                    aiml::rt::err_print("[ssh-srv] relay %s %zd bytes (write rc=%d)\n",
                                            i == 0 ? "stdout" : "stderr", static_cast<ssize_t>(n), w);
                                }
                            }
                        }
                    }

                    /* The child is reaped EXACTLY ONCE and the result remembered.
                     * Before, the condition was `waitpid(...) == pid && !any`: in the
                     * round with the last data `any` was true AND the child was reaped
                     * at the same time — afterwards waitpid only returned -1, the condition could never
                     * be met again, and the loop ran forever (the server never sent
                     * an exit status, the client waited for it). */
                    if (!reaped) {
                        const pid_t done = waitpid(pid, &st, WNOHANG);
                        if (done == pid)      { reaped = true; }
                        else if (done < 0)    { reaped = true; st = -1; } else {
                            // No other case.
                        }
                    }
                    if (reaped && !any) {
                        /* Fetch the remainder before the status goes out — otherwise the last line is missing. */
                        for (int32_t i = 0; i < 2; i++) {
                            for (;;) {
                                const ssize_t n = read(i == 0 ? out_p[0] : err_p[0], buf.data(), sizeof buf);
                                if (n <= 0) { break; }
                                if (i == 0) {
                                    if (ssh_channel_write(chan, buf.data(), static_cast<uint32_t>(n)) < 0) { break; }   // channel gone: stop draining
                                }
                                else        { static_cast<void>(ssh_channel_write_stderr(chan, buf.data(), static_cast<uint32_t>(n))); }
                            }
                        }
                        const int32_t code = (st >= 0 && WIFEXITED(st)) ? WEXITSTATUS(st) : -1;
                        const int32_t sx = ssh_channel_request_send_exit_status(chan, code);
                        if (trace_on()) {
                            aiml::rt::err_print("[ssh-srv] exit status %d sent (rc=%d)\n", code, sx);
                        }
                        break;
                    }
                }

                if (child_in_open) { static_cast<void>(close(in_p[1])); }
                static_cast<void>(close(out_p[0])); static_cast<void>(close(err_p[0]));
                static_cast<void>(ssh_channel_send_eof(chan));
                static_cast<void>(ssh_channel_close(chan));
            }
        }
    }
}

void serve_session(AimlSshTestServer* srv, ssh_session s) {
    ssh_set_auth_methods(s, SSH_AUTH_METHOD_PASSWORD);
    bool authed = false;
    ssh_channel chan = nullptr;

    /* ssh_message_get blocks; without a time limit stop() could not end the
     * thread (the pthread_join hung).  Polling the session fd was
     * the wrong way: libssh buffers internally, so a message is
     * ready while nothing new arrives on the socket — after the first
     * command no message ever arrived again because of that.  Instead a
     * short time limit on the session: message_get returns regularly,
     * and the loop checks `running`. */
    intptr_t tmo_usec = 100000;
    if (ssh_options_set(s, SSH_OPTIONS_TIMEOUT_USEC, &tmo_usec) != SSH_OK) {
        aiml::rt::err_print("[ssh-srv] could not set the session timeout; stop() waits for the client\n");
    }
    for (;;) {
        if (srv->running == 0) { break; }
        const ssh_message m = ssh_message_get(s);
        if (m == nullptr) {
            /* No message does NOT necessarily mean "connection gone" — after
             * a finished channel there used to be a break here, the session was
             * disconnected, and every further exec of the client failed. */
            if (ssh_is_connected(s) != 0) { continue; }
            break;
        }
        const int32_t type = ssh_message_type(m);
        const int32_t sub  = ssh_message_subtype(m);
        if (trace_on()) {
            aiml::rt::err_print("[ssh-srv] msg type=%d sub=%d authed=%d chan=%p\n",
                    type, sub, static_cast<int>(authed), static_cast<void*>(chan));
        }

        if (!authed) {
            if (type == SSH_REQUEST_AUTH && sub == SSH_AUTH_METHOD_PASSWORD) {
                const char* const u = ssh_message_auth_user(m);
                const char* const p = ssh_message_auth_password(m);
                if (u != nullptr && p != nullptr && srv->user == u && srv->pass == p) {
                    authed = true;
                    static_cast<void>(ssh_message_auth_reply_success(m, 0));
                    ssh_message_free(m);
                    continue;
                }
            }
            static_cast<void>(ssh_message_reply_default(m));   /* abgelehnt */
            ssh_message_free(m);
            continue;
        }

        if (type == SSH_REQUEST_CHANNEL_OPEN && sub == SSH_CHANNEL_SESSION) {
            chan = ssh_message_channel_request_open_reply_accept(m);
            ssh_message_free(m);
            continue;
        }
        if (type == SSH_REQUEST_CHANNEL && sub == SSH_CHANNEL_REQUEST_EXEC && chan != nullptr) {
            const char* const cmd = ssh_message_channel_request_command(m);
            std::string copy = cmd != nullptr ? cmd : "";
            static_cast<void>(ssh_message_channel_request_reply_success(m));
            ssh_message_free(m);
            relay_command(chan, copy.c_str());
            ssh_channel_free(chan);
            chan = nullptr;
            continue;
        }
        static_cast<void>(ssh_message_reply_default(m));
        ssh_message_free(m);
    }
    if (chan != nullptr) { ssh_channel_free(chan); }
}

void* serve_loop(void* arg) {
    AimlSshTestServer* srv = static_cast<AimlSshTestServer*>(arg);
    /* Polling the LISTENER fd is right here (unlike with the
     * session fd, where libssh buffers internally): for a listener "readable"
     * means exactly "a connection is waiting".  `ssh_bind_set_blocking(b, 0)`
     * alone was not enough — ssh_bind_accept stayed blocked, the
     * thread never saw `running == 0`, and stop()+join hung. */
    int32_t bfd = ssh_bind_get_fd(srv->b);
    while (srv->running != 0) {
        struct pollfd lpf = { bfd, POLLIN, 0 };
        int32_t lp = poll(&lpf, 1, 50);
        if (lp <= 0) { continue; }

        ssh_session s = ssh_new();
        if (s == nullptr) { break; }
        int32_t rc = ssh_bind_accept(srv->b, s);
        if (rc != SSH_OK) {
            ssh_free(s);
            continue;
        }
        /* The bind's non-blocking mode carries over to the accepted
         * session; then the key exchange only returns SSH_AGAIN.
         * From here on it is served blocking — the thread belongs to this
         * one session anyway. */
        ssh_set_blocking(s, 1);
        int32_t cfd = ssh_get_fd(s);
        if (cfd >= 0) { static_cast<void>(fcntl(cfd, F_SETFD, fcntl(cfd, F_GETFD) | FD_CLOEXEC)); }
        if (ssh_handle_key_exchange(s) == SSH_OK) { serve_session(srv, s); }
        else { aiml::rt::err_print("[ssh] test server: key exchange failed: %s\n", ssh_get_error(s)); }
        ssh_disconnect(s);
        ssh_free(s);
    }
    if (srv->b != nullptr) { ssh_bind_free(srv->b); srv->b = nullptr; }
    return nullptr;
}

} // namespace

/* ── Client ─────────────────────────────────────────────────────────────────*/

extern "C" void* aiml_ssh_connect(const char* host, int32_t port,
                                  const char* user, int32_t timeout_ms) {
    if (host == nullptr || user == nullptr) { return nullptr; }
    AimlSshSession* const sess = new AimlSshSession();
    sess->s = ssh_new();
    if (sess->s == nullptr) { delete sess; return nullptr; }

    int32_t p = port > 0 ? port : 22;
    intptr_t tmo = timeout_ms > 0 ? timeout_ms / 1000 : 10;
    if (tmo < 1) { tmo = 1; }
    // A rejected option (a host or user libssh cannot parse) must not leave a
    // default in place: the session would connect somewhere else, or as someone else.
    // Each step runs only while the ones before it succeeded.
    bool connected = ssh_options_set(sess->s, SSH_OPTIONS_HOST, host) == SSH_OK;
    if (connected) { connected = ssh_options_set(sess->s, SSH_OPTIONS_PORT, &p) == SSH_OK; }
    if (connected) { connected = ssh_options_set(sess->s, SSH_OPTIONS_USER, user) == SSH_OK; }
    if (connected) { connected = ssh_options_set(sess->s, SSH_OPTIONS_TIMEOUT, &tmo) == SSH_OK; }

    if (connected) { connected = ssh_connect(sess->s) == SSH_OK; }
    if (!connected) {
        note_err(sess);
        aiml::rt::err_print("[ssh] connect %s:%d failed: %s\n", host, p, sess->err.c_str());
        ssh_free(sess->s);
        delete sess;
        return nullptr;
    }

    /* Determine the fingerprint immediately: from here on the host key exists, the
     * password does not yet — exactly the order §3 needs. */
    ssh_key key = nullptr;
    if (ssh_get_server_publickey(sess->s, &key) == SSH_OK) {
        unsigned char* hash = nullptr;
        size_t hlen = 0;
        if (ssh_get_publickey_hash(key, SSH_PUBLICKEY_HASH_SHA256, &hash, &hlen) == 0) {
            char* const fp = ssh_get_fingerprint_hash(SSH_PUBLICKEY_HASH_SHA256, hash, hlen);
            if (fp != nullptr) { sess->fp = fp; ssh_string_free_char(fp); }
            ssh_clean_pubkey_hash(&hash);
        }
        ssh_key_free(key);
    }
    return sess;
}

extern "C" const char* aiml_ssh_fingerprint(void* s) {
    AimlSshSession* const sess = static_cast<AimlSshSession*>(s);
    return aiml_str_dup(sess != nullptr ? sess->fp.c_str() : "");
}

extern "C" int32_t aiml_ssh_accept_host(void* s, const char* expected) {
    AimlSshSession* const sess = static_cast<AimlSshSession*>(s);
    if (sess == nullptr) { return 0; }
    if (sess->fp.empty()) { return 0; }          /* no key, no trust */
    if (expected == nullptr || *expected == 0) {            /* trust on first use, ausgeschrieben */
        sess->verified = true;
        return 1;
    }
    sess->verified = (sess->fp == expected);
    if (!sess->verified) {
        aiml::rt::err_print("[ssh] host key mismatch: have %s\n", sess->fp.c_str());
    }
    return sess->verified ? 1 : 0;
}

extern "C" int32_t aiml_ssh_auth_password(void* s, const char* pw) {
    AimlSshSession* const sess = static_cast<AimlSshSession*>(s);
    if (sess == nullptr || sess->s == nullptr || !sess->verified) { return 0; }
    const int32_t rc = ssh_userauth_password(sess->s, nullptr, pw != nullptr ? pw : "");
    if (rc != SSH_AUTH_SUCCESS) { note_err(sess); }
    return rc == SSH_AUTH_SUCCESS ? 1 : 0;
}

extern "C" int32_t aiml_ssh_auth_pubkey_auto(void* s) {
    AimlSshSession* const sess = static_cast<AimlSshSession*>(s);
    if (sess == nullptr || sess->s == nullptr || !sess->verified) { return 0; }
    const int32_t rc = ssh_userauth_publickey_auto(sess->s, nullptr, nullptr);
    if (rc != SSH_AUTH_SUCCESS) { note_err(sess); }
    return rc == SSH_AUTH_SUCCESS ? 1 : 0;
}

extern "C" void* aiml_ssh_exec(void* s, const char* cmd) {
    AimlSshSession* const sess = static_cast<AimlSshSession*>(s);
    if (sess == nullptr || sess->s == nullptr || !sess->verified || cmd == nullptr) { return nullptr; }
    const ssh_channel c = ssh_channel_new(sess->s);
    if (c == nullptr) { note_err(sess); return nullptr; }
    if (ssh_channel_open_session(c) != SSH_OK) {
        note_err(sess); ssh_channel_free(c); return nullptr;
    }
    if (ssh_channel_request_exec(c, cmd) != SSH_OK) {
        note_err(sess); static_cast<void>(ssh_channel_close(c)); ssh_channel_free(c); return nullptr;
    }
    AimlSshChannel* const ch = new AimlSshChannel();
    ch->c = c;
    ch->owner = sess;
    return ch;
}

extern "C" int32_t aiml_ssh_ch_write(void* c, const char* text) {
    AimlSshChannel* const ch = static_cast<AimlSshChannel*>(c);
    if (ch == nullptr || ch->c == nullptr || text == nullptr) { return 0; }
    const int32_t n = ssh_channel_write(ch->c, text, static_cast<uint32_t>(aiml::rt::str_length(text)));
    return n > 0 ? n : 0;
}

extern "C" int32_t aiml_ssh_ch_write_buffer(void* c, void* data, int32_t len) {
    AimlSshChannel* const ch = static_cast<AimlSshChannel*>(c);
    if (ch == nullptr || ch->c == nullptr || data == nullptr || len <= 0) { return 0; }
    const int32_t n = ssh_channel_write(ch->c, data, static_cast<uint32_t>(len));
    return n > 0 ? n : 0;
}

extern "C" int32_t aiml_ssh_ch_send_eof(void* c) {
    AimlSshChannel* const ch = static_cast<AimlSshChannel*>(c);
    if (ch == nullptr || ch->c == nullptr) { return 0; }
    return ssh_channel_send_eof(ch->c) == SSH_OK ? 1 : 0;
}

extern "C" const char* aiml_ssh_ch_read_out(void* c, int32_t max_bytes) {
    AimlSshChannel* ch = static_cast<AimlSshChannel*>(c);
    if (ch == nullptr) { return ""; }
    if (ch->out_buf.empty()) { pump(ch, 2000); }
    std::string taken = take(ch->out_buf, max_bytes);
    return aiml_str_dup(taken.c_str());
}

extern "C" const char* aiml_ssh_ch_read_err(void* c, int32_t max_bytes) {
    AimlSshChannel* ch = static_cast<AimlSshChannel*>(c);
    if (ch == nullptr) { return ""; }
    if (ch->err_buf.empty()) { pump(ch, 2000); }
    std::string taken = take(ch->err_buf, max_bytes);
    return aiml_str_dup(taken.c_str());
}

extern "C" int32_t aiml_ssh_ch_is_eof(void* c) {
    AimlSshChannel* const ch = static_cast<AimlSshChannel*>(c);
    if (ch == nullptr || ch->c == nullptr) { return 1; }
    pump(ch, 0);
    return ch->eof_seen ? 1 : 0;
}

extern "C" int32_t aiml_ssh_ch_exit_code(void* c) {
    AimlSshChannel* const ch = static_cast<AimlSshChannel*>(c);
    if (ch == nullptr || ch->c == nullptr) { return -1; }
    /* Pump until the status is there — the output lands in the buffers on the way
     * and stays fetchable for read_out/read_err.  Do NOT stop at EOF: the
     * exit-status request comes as a channel request of its own and can arrive after the
     * EOF; stopping on EOF left the status at -1. */
    for (int32_t i = 0; i < 250; i++) {
        if (ch->status >= 0) { break; }
        pump(ch, 20);
        const int32_t st = ssh_channel_get_exit_status(ch->c);
        if (trace_on() && (i % 25) == 0) {
            aiml::rt::err_print("[ssh-cli] exit_code try %d: st=%d eof=%d\n", i, st, static_cast<int>(ch->eof_seen));
        }
        if (st != -1) { ch->status = st; break; }
    }
    return ch->status;
}

extern "C" void aiml_ssh_ch_close(void* c) {
    AimlSshChannel* const ch = static_cast<AimlSshChannel*>(c);
    if (ch == nullptr) { return; }
    if (ch->c != nullptr) {
        static_cast<void>(ssh_channel_close(ch->c));
        ssh_channel_free(ch->c);
        ch->c = nullptr;
    }
    delete ch;
}

extern "C" void aiml_ssh_close(void* s) {
    AimlSshSession* const sess = static_cast<AimlSshSession*>(s);
    if (sess == nullptr) { return; }
    if (sess->s != nullptr) { ssh_disconnect(sess->s); ssh_free(sess->s); sess->s = nullptr; }
    delete sess;
}

extern "C" const char* aiml_ssh_last_error(void* s) {
    AimlSshSession* const sess = static_cast<AimlSshSession*>(s);
    return aiml_str_dup(sess != nullptr ? sess->err.c_str() : "");
}

/* ── Test server (spec/32_6 §7) — ONLY for tests ─────────────────────────────
 * Executes what it receives.  Hence fenced in: only 127.0.0.1, a single
 * credential pair, a one-time host key per run, and `test_` in the name. */

extern "C" void* aiml_ssh_test_listen(int32_t port, const char* user, const char* pass) {
    if (user == nullptr || pass == nullptr || port <= 0) { return nullptr; }
    AimlSshTestServer* const srv = new AimlSshTestServer();
    srv->user = user; srv->pass = pass; srv->port = port;
    srv->b = ssh_bind_new();
    if (srv->b == nullptr) { delete srv; return nullptr; }

    ssh_key host_key = nullptr;
    if (ssh_pki_generate(SSH_KEYTYPE_ED25519, 0, &host_key) != SSH_OK || host_key == nullptr) {
        ssh_bind_free(srv->b); delete srv; return nullptr;
    }
    /* IMPORT_KEY takes the key in memory — no file on disk
     * that could be left behind.  The bind takes over ownership. */
    const char* const addr = "127.0.0.1";
    int32_t p = port;
    bool configured = ssh_bind_options_set(srv->b, SSH_BIND_OPTIONS_BINDADDR, addr) == SSH_OK;
    if (configured) { configured = ssh_bind_options_set(srv->b, SSH_BIND_OPTIONS_BINDPORT, &p) == SSH_OK; }
    if (configured) { configured = ssh_bind_options_set(srv->b, SSH_BIND_OPTIONS_IMPORT_KEY, host_key) == SSH_OK; }
    if (!configured) {
        ssh_key_free(host_key);
        ssh_bind_free(srv->b); delete srv; return nullptr;
    }

    unsigned char* hash = nullptr;
    size_t hlen = 0;
    if (ssh_get_publickey_hash(host_key, SSH_PUBLICKEY_HASH_SHA256, &hash, &hlen) == 0) {
        char* const fp = ssh_get_fingerprint_hash(SSH_PUBLICKEY_HASH_SHA256, hash, hlen);
        if (fp != nullptr) { srv->fp = fp; ssh_string_free_char(fp); }
        ssh_clean_pubkey_hash(&hash);
    }

    if (ssh_bind_listen(srv->b) != SSH_OK) {
        aiml::rt::err_print("[ssh] test_listen on 127.0.0.1:%d failed: %s\n",
                port, ssh_get_error(srv->b));
        ssh_bind_free(srv->b); delete srv; return nullptr;
    }
    /* FD_CLOEXEC: relay_command forks and execs /bin/sh.  Without it every
     * child inherits the listener — a surviving child kept the port occupied after the
     * server ended, and the next run found it taken. */
    const int32_t lfd = ssh_bind_get_fd(srv->b);
    if (lfd >= 0) { static_cast<void>(fcntl(lfd, F_SETFD, fcntl(lfd, F_GETFD) | FD_CLOEXEC)); }
    return srv;
}

extern "C" const char* aiml_ssh_test_fingerprint(void* s) {
    AimlSshTestServer* const srv = static_cast<AimlSshTestServer*>(s);
    return aiml_str_dup(srv != nullptr ? srv->fp.c_str() : "");
}

extern "C" void* aiml_ssh_test_serve_async(void* s) {
    AimlSshTestServer* const srv = static_cast<AimlSshTestServer*>(s);
    if (srv == nullptr) { return nullptr; }
    srv->running = 1;
    ThreadHandle* const h = static_cast<ThreadHandle*>(aiml::rt::mem_alloc_zeroed(1, sizeof(ThreadHandle)));
    if (pthread_create(&srv->tid, nullptr, &serve_loop, srv) != 0) {
        // No thread: the handle counts as detached, so a join raises
        // InvalidThreadStateException instead of joining thread id 0.
        static_cast<void>(aiml::rt::file_print(stderr, "[aiml] ssh: cannot start the test server thread\n"));
        srv->running = 0;
        if (h != nullptr) { h->detached = 1; }
        return h;
    }
    if (h != nullptr) { h->tid = static_cast<int64_t>(srv->tid); }
    return h;
}

/* Only SIGNAL — do not join.  Reaping happens via the thread_handle that
 * serve_async returned (pattern as in http_server_stop).  Joining here as well
 * meant that the caller's subsequent `srv_thread.join` joins the same
 * pthread a SECOND time — undefined, and in practice a hang
 * exactly at the end of the test, after all checks had already passed.
 *
 * The ssh_bind is freed by the thread when it ends: freeing it
 * here while the thread is still in accept would be a
 * use-after-free.  The small server struct is left behind (test area,
 * one object per run) — freeing it would be unsafe, because `fingerprint`
 * may still be called afterwards. */
extern "C" void aiml_ssh_test_stop(void* s) {
    AimlSshTestServer* const srv = static_cast<AimlSshTestServer*>(s);
    if (srv == nullptr) { return; }
    srv->running = 0;
}

#else /* wasm32 / Android: no TCP, no SSH (spec/32_6 §8) */

extern "C" void*       aiml_ssh_connect(const char*, int32_t, const char*, int32_t) { return nullptr; }
extern "C" const char* aiml_ssh_fingerprint(void*)                { return ""; }
extern "C" int32_t     aiml_ssh_accept_host(void*, const char*)   { return 0; }
extern "C" int32_t     aiml_ssh_auth_password(void*, const char*)  { return 0; }
extern "C" int32_t     aiml_ssh_auth_pubkey_auto(void*)           { return 0; }
extern "C" void*       aiml_ssh_exec(void*, const char*)          { return nullptr; }
extern "C" int32_t     aiml_ssh_ch_write(void*, const char*)      { return 0; }
extern "C" int32_t     aiml_ssh_ch_write_buffer(void*, void*, int32_t) { return 0; }
extern "C" int32_t     aiml_ssh_ch_send_eof(void*)                { return 0; }
extern "C" const char* aiml_ssh_ch_read_out(void*, int32_t)       { return ""; }
extern "C" const char* aiml_ssh_ch_read_err(void*, int32_t)       { return ""; }
extern "C" int32_t     aiml_ssh_ch_is_eof(void*)                  { return 1; }
extern "C" int32_t     aiml_ssh_ch_exit_code(void*)               { return -1; }
extern "C" void        aiml_ssh_ch_close(void*)                   {}
extern "C" void        aiml_ssh_close(void*)                      {}
extern "C" const char* aiml_ssh_last_error(void*)                 { return ""; }
extern "C" void*       aiml_ssh_test_listen(int32_t, const char*, const char*) { return nullptr; }
extern "C" const char* aiml_ssh_test_fingerprint(void*)           { return ""; }
extern "C" void*       aiml_ssh_test_serve_async(void*)           { return nullptr; }
extern "C" void        aiml_ssh_test_stop(void*)                  {}

#endif
