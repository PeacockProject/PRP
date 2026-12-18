/* NDJSON framing, control connections, lease handling and daemon->client requests. */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "daemon.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

session_t *daemon_active_session(daemon_t *d) {
    for (int i = 0; i < PRPD_MAX_CONNS; i++) {
        if (d->conns[i].fd >= 0 && d->conns[i].active) return &d->conns[i];
    }
    return NULL;
}

void session_dispatch_request(daemon_t *d, session_t *s, const char *id, const char *method, json_val *params) {
    methods_handle(d, s, id, method, params);
}

int session_send_raw(session_t *s, const char *data, size_t len) {
    if (!s || s->fd < 0 || !data || len == 0) return -1;
    if (s->out_off > 0 && s->out_off == s->out.len) {
        s->out.len = 0;
        s->out_off = 0;
        if (s->out.data) s->out.data[0] = '\0';
    }
    sb_putn(&s->out, data, len);
    return s->out.oom ? -1 : 0;
}

int session_send_json(session_t *s, const sbuf *b) {
    if (!b || !b->data) return -1;
    if (session_send_raw(s, b->data, b->len) != 0) return -1;
    return session_send_raw(s, "\n", 1);
}

static void respond_wrap(session_t *s, const char *id, const char *body_fmt, const char *result_raw) {
    if (!s || s->fd < 0) return;
    sbuf b;
    sb_init(&b);
    sb_puts(&b, "{\"type\":\"res\",");
    sb_json_key(&b, "id"); sb_json_str(&b, id ? id : ""); sb_putc(&b, ',');
    sb_puts(&b, body_fmt);
    if (result_raw) sb_puts(&b, result_raw);
    sb_putc(&b, '}');
    session_send_json(s, &b);
    sb_free(&b);
}

void session_respond_raw(session_t *s, const char *id, const char *result_json) {
    respond_wrap(s, id, "\"ok\":true,\"result\":", result_json ? result_json : "null");
}

void session_respond_sbuf(session_t *s, const char *id, sbuf *result) {
    if (!result || !result->data) {
        session_respond_raw(s, id, "null");
        return;
    }
    respond_wrap(s, id, "\"ok\":true,\"result\":", result->data);
}

void session_respond_error(session_t *s, const char *id, const char *code, const char *msg) {
    if (!s || s->fd < 0) return;
    sbuf b;
    sb_init(&b);
    sb_puts(&b, "{\"type\":\"res\",");
    sb_json_key(&b, "id"); sb_json_str(&b, id ? id : ""); sb_putc(&b, ',');
    sb_puts(&b, "\"ok\":false,");
    sb_json_key(&b, "error");
    sb_putc(&b, '{');
    sb_json_key(&b, "code"); sb_json_str(&b, code ? code : "error"); sb_putc(&b, ',');
    sb_json_key(&b, "message"); sb_json_str(&b, msg ? msg : "");
    sb_puts(&b, "}}");
    session_send_json(s, &b);
    sb_free(&b);
}

void session_emit_sbuf(daemon_t *d, const char *event, sbuf *data) {
    session_t *s = daemon_active_session(d);
    if (!s) return;
    sbuf b;
    sb_init(&b);
    sb_putc(&b, '{');
    sb_json_key(&b, "type"); sb_json_str(&b, "evt"); sb_putc(&b, ',');
    sb_json_key(&b, "event"); sb_json_str(&b, event); sb_putc(&b, ',');
    sb_json_key(&b, "data");
    if (data && data->data) sb_puts(&b, data->data);
    else sb_puts(&b, "{}");
    sb_putc(&b, '}');
    session_send_json(s, &b);
    sb_free(&b);
}

void session_emit(daemon_t *d, const char *event, const char *data_json) {
    sbuf b;
    sb_init(&b);
    sb_puts(&b, data_json ? data_json : "{}");
    session_emit_sbuf(d, event, &b);
    sb_free(&b);
}

void session_close_conn(daemon_t *d, session_t *s, const char *reason) {
    (void)d; (void)reason;
    if (!s) return;
    if (s->fd >= 0) close(s->fd);
    s->fd = -1;
    s->active = 0;
    s->hello_done = 0;
    s->close_after_flush = 0;
    sb_free(&s->in);
    sb_free(&s->out);
    memset(s, 0, sizeof(*s));
    s->fd = -1;
}

static void fail_proxied_install_on_disconnect(daemon_t *d) {
    task_t *t = &d->task;
    if (!t->present || !t->active) return;
    if (strcmp(t->kind, "install") != 0) return;
    if (!t->pre.proxy[0]) return;
    task_fail(d, t, "desktop_disconnected",
              "Desktop connection lost, so internet forwarding stopped. The install was stopped. Reconnect the desktop session and try again.");
}

void session_disconnect(daemon_t *d, session_t *s, const char *reason) {
    if (!s) return;
    if (s->active) {
        s->active = 0;
        /* A forwarded install depends on this session's reverse proxy; stop it
         * now instead of letting it fail later with a confusing download error.
         * Installs using the phone's own network keep running. */
        fail_proxied_install_on_disconnect(d);
        pending_cancel_all(d, "cancelled", "desktop session disconnected");
        terminals_close_all(d, s);
        daemon_update_marker(d, 0);
        daemon_write_state(d);
    }
    session_close_conn(d, s, reason);
}

pending_t *pending_request(daemon_t *d, const char *method, const char *params_json,
                           const char *task_id, long long timeout_ms,
                           pending_cb cb, void *ctx) {
    session_t *s = daemon_active_session(d);
    if (!s) {
        if (cb) cb(d, NULL, 0, NULL, "no_session", "desktop is not connected");
        return NULL;
    }
    pending_t *p = calloc(1, sizeof(*p));
    if (!p) {
        if (cb) cb(d, NULL, 0, NULL, "internal", "out of memory");
        return NULL;
    }
    d->req_counter++;
    snprintf(p->id, sizeof p->id, "d%lu", d->req_counter);
    snprintf(p->method, sizeof p->method, "%s", method ? method : "");
    if (task_id) snprintf(p->task_id, sizeof p->task_id, "%s", task_id);
    p->deadline_ms = util_now_ms() + (timeout_ms > 0 ? timeout_ms : PRPD_PROMPT_TIMEOUT_MS);
    p->cb = cb;
    p->ctx = ctx;
    p->next = d->pending;
    d->pending = p;

    sbuf b;
    sb_init(&b);
    sb_putc(&b, '{');
    sb_json_key(&b, "type"); sb_json_str(&b, "req"); sb_putc(&b, ',');
    sb_json_key(&b, "id"); sb_json_str(&b, p->id); sb_putc(&b, ',');
    sb_json_key(&b, "method"); sb_json_str(&b, p->method); sb_putc(&b, ',');
    sb_json_key(&b, "params");
    sb_puts(&b, params_json && *params_json ? params_json : "{}");
    sb_putc(&b, '}');
    session_send_json(s, &b);
    sb_free(&b);
    return p;
}

void pending_complete(daemon_t *d, pending_t *p, int ok, json_val *result,
                      const char *code, const char *msg) {
    if (!d || !p) return;
    pending_t **pp = &d->pending;
    while (*pp && *pp != p) pp = &(*pp)->next;
    if (*pp == p) *pp = p->next;
    pending_cb cb = p->cb;
    void *ctx = p->ctx;
    if (cb) cb(d, p, ok, result, code, msg);
    free(p);
    (void)ctx;
}

void pending_cancel_task(daemon_t *d, const char *task_id, const char *code, const char *msg) {
    if (!task_id || !*task_id) return;
    for (;;) {
        pending_t *match = NULL;
        for (pending_t *p = d->pending; p; p = p->next) {
            if (!strcmp(p->task_id, task_id)) { match = p; break; }
        }
        if (!match) break;
        pending_complete(d, match, 0, NULL, code ? code : "cancelled", msg ? msg : "task ended");
    }
}

void pending_cancel_all(daemon_t *d, const char *code, const char *msg) {
    while (d->pending) {
        pending_complete(d, d->pending, 0, NULL,
                         code ? code : "cancelled", msg ? msg : "cancelled");
    }
}

void pending_check_timeouts(daemon_t *d) {
    long long now = util_now_ms();
    for (;;) {
        pending_t *expired = NULL;
        for (pending_t *p = d->pending; p; p = p->next) {
            if (now >= p->deadline_ms) { expired = p; break; }
        }
        if (!expired) break;
        pending_complete(d, expired, 0, NULL, "timeout", "request timed out");
    }
}

void session_handle_hello(daemon_t *d, session_t *s, const char *id, json_val *params) {
    int proto = (int)json_obj_int(params, "proto", 0);
    if (proto != PRPD_PROTO) {
        char msg[96];
        snprintf(msg, sizeof msg, "unsupported protocol version %d (need %d)", proto, PRPD_PROTO);
        session_respond_error(s, id, "unsupported_proto", msg);
        s->hello_done = 1;
        s->close_after_flush = 1;
        return;
    }

    session_t *other = daemon_active_session(d);
    if (other && other != s) {
        if (util_now_ms() - other->last_hb_ms <= prpd_lease_timeout_ms()) {
            session_respond_error(s, id, "busy", "another desktop session is active");
            s->hello_done = 1;
            s->close_after_flush = 1;
            return;
        }
        session_disconnect(d, other, "stale lease");
    }

    s->active = 1;
    s->hello_done = 1;
    s->last_hb_ms = util_now_ms();
    d->session_counter++;
    unsigned x = (unsigned)d->rand_state ^ (unsigned)(util_now_epoch() * 2654435761u) ^
                 (unsigned)(d->session_counter * 40503u) ^ (unsigned)getpid();
    if (!(x & 0xffff)) x = 0x7f3a;
    snprintf(s->id, sizeof s->id, "s-%04x", x & 0xffff);

    daemon_update_marker(d, 1);
    daemon_write_state(d);
    sbuf result;
    sb_init(&result);
    methods_hello_result(d, s, &result);
    session_respond_sbuf(s, id, &result);
    sb_free(&result);
}

void session_handle_line(daemon_t *d, session_t *s, const char *line) {
    json_val *v = json_parse(line);
    if (!v || v->type != JSON_OBJ) {
        json_free(v);
        session_respond_error(s, "", "bad_json", "malformed JSON request");
        return;
    }
    const char *type = json_obj_str(v, "type", "");
    if (!strcmp(type, "req")) {
        const char *id = json_obj_str(v, "id", "");
        const char *method = json_obj_str(v, "method", "");
        json_val *params = json_obj_get(v, "params");
        if (!s->hello_done) {
            if (!strcmp(method, "hello")) {
                session_handle_hello(d, s, id, params);
            } else {
                session_respond_error(s, id, "not_ready", "send hello first");
            }
        } else if (s->active) {
            if (!strcmp(method, "hello")) {
                /* Re-hello on the same connection refreshes the lease and returns a snapshot. */
                s->last_hb_ms = util_now_ms();
                daemon_update_marker(d, 1);
                sbuf result;
                sb_init(&result);
                methods_hello_result(d, s, &result);
                session_respond_sbuf(s, id, &result);
                sb_free(&result);
            } else {
                session_dispatch_request(d, s, id, method, params);
            }
        }
    } else if (!strcmp(type, "res")) {
        const char *id = json_obj_str(v, "id", "");
        pending_t *p = NULL;
        for (pending_t *it = d->pending; it; it = it->next) {
            if (!strcmp(it->id, id)) { p = it; break; }
        }
        if (p) {
            int ok = json_obj_bool(v, "ok", 0);
            json_val *result = json_obj_get(v, "result");
            json_val *err = json_obj_get(v, "error");
            const char *code = json_obj_str(err, "code", ok ? "" : "error");
            const char *msg = json_obj_str(err, "message", ok ? "" : "request failed");
            pending_complete(d, p, ok, result, code, msg);
        }
    }
    json_free(v);
}
