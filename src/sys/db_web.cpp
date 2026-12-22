/*
 * db_web.cpp — see db_web.h and spec/31 §6.11.
 *
 * One IndexedDB database "aiondb" with one object store "kv".  Key of an entry:
 * [store, key bytes]; value: {b: Uint8Array, r: 1 if written with set_blob}.
 *
 * Write queue: a Map from entry id to the change, in the order of the first write.  A
 * later write of the same key replaces the earlier one.  The queue is written when the
 * program gives control back (microtask), one transaction at a time; what arrives
 * meanwhile forms the next one.  A refused transaction (quota) puts its changes back
 * in front of the queue and is tried again every 5 s and with every new change.
 */
#ifdef __EMSCRIPTEN__
#include "db_web.h"
#include <emscripten.h>

EM_JS_DEPS(aiml_db_web, "$UTF8ToString,$stringToUTF8,$lengthBytesUTF8");

EM_JS(void, aiml_db_web_js_init, (), {
    if (globalThis.aimlDbWeb) return;
    var W = { db: null, opening: null, queue: new Map(), busy: false, planned: false,
              retry: 0, waiters: [], error: "" };
    globalThis.aimlDbWeb = W;

    W.open = function () {
        if (W.db) return Promise.resolve(W.db);
        if (W.opening) return W.opening;
        W.opening = new Promise(function (ok, bad) {
            if (typeof indexedDB === "undefined" || !indexedDB) { bad(new Error("no IndexedDB here")); return; }
            var rq = indexedDB.open("aiondb", 1);
            rq.onupgradeneeded = function () { rq.result.createObjectStore("kv"); };
            rq.onerror = function () { bad(rq.error); };
            rq.onsuccess = function () {
                W.db = rq.result;
                /* closed from outside (site data deleted, newer version in another tab) */
                W.db.onclose = function () { W.db = null; };
                W.db.onversionchange = function () { W.db.close(); W.db = null; };
                ok(W.db);
            };
        }).finally(function () { W.opening = null; });
        return W.opening;
    };

    W.text = function (e) { return e ? ((e.name || "Error") + ": " + (e.message || "")) : "transaction aborted"; };

    /* `c` = {s: store, k: key bytes or null for clear, v: value or null for delete} */
    W.enqueue = function (q, c) {
        if (!c.k) {
            q.forEach(function (o, id) { if (o.s === c.s) q.delete(id); });
            q.set("c" + c.s, c);
            return;
        }
        var id = "k" + c.s + "\u0000";
        for (var i = 0; i < c.k.length; i++) id += String.fromCharCode(c.k[i]);
        q.set(id, c);
    };

    W.settle = function (rc) {
        var w = W.waiters;
        W.waiters = [];
        w.forEach(function (f) { f(rc); });
    };

    W.failed = function (batch, e) {
        W.busy = false;
        W.error = W.text(e);
        console.error("[AionDB] browser storage refused " + batch.size + " changes: " + W.error);
        W.queue.forEach(function (c) { W.enqueue(batch, c); });
        W.queue = batch;
        if (!W.retry) W.retry = setTimeout(function () { W.retry = 0; W.flush(); }, 5000);
        W.settle(-1);
    };

    W.flush = function () {
        W.planned = false;
        if (W.busy) return;
        if (!W.queue.size) { W.settle(0); return; }
        W.busy = true;
        var batch = W.queue;
        W.queue = new Map();
        var write = function (tx) {
            var os = tx.objectStore("kv");
            var why = null;
            tx.oncomplete = function () { W.busy = false; W.error = ""; W.flush(); };
            tx.onabort = function () { W.failed(batch, tx.error || why); };
            try {
                batch.forEach(function (c) {
                    if (!c.k) os.delete(IDBKeyRange.bound([c.s], [c.s, []]));
                    else if (c.v) os.put(c.v, [c.s, c.k]);
                    else os.delete([c.s, c.k]);
                });
                /* Commit without waiting for the answers: it shortens the time in which
                 * a page that is being left would still lose the transaction. */
                tx.commit();
            } catch (e) {
                why = e;
                try { tx.abort(); } catch (gone) { /* already aborting: onabort follows */ }
            }
        };
        /* An open database is used at once, without a further microtask: on pagehide
         * nothing later may still run.  transaction() throws if it was closed. */
        var tx = null;
        if (W.db) {
            try { tx = W.db.transaction("kv", "readwrite"); } catch (e) { W.db = null; }
        }
        if (tx) { write(tx); return; }
        W.open().then(function (db) { return db.transaction("kv", "readwrite"); })
                .then(write, function (e) { W.failed(batch, e); });
    };

    W.add = function (c) {
        W.enqueue(W.queue, c);
        if (!W.planned) { W.planned = true; queueMicrotask(W.flush); }
    };

    if (typeof document !== "undefined") {
        document.addEventListener("visibilitychange", function () { if (document.hidden) W.flush(); });
        window.addEventListener("pagehide", W.flush);
    }
});

EM_ASYNC_JS(uint8_t*, aiml_db_web_js_load, (const char* store), {
    var W = globalThis.aimlDbWeb;
    var name = UTF8ToString(store);
    try {
        /* what this page has queued belongs to the state that is read */
        await new Promise(function (ok) { W.waiters.push(ok); W.flush(); });
        W.queue.forEach(function (c) { if (c.s === name) throw new Error("unwritten changes, " + W.error); });
        var db = await W.open();
        var got = await new Promise(function (ok, bad) {
            var os = db.transaction("kv", "readonly").objectStore("kv");
            var range = IDBKeyRange.bound([name], [name, []]);
            var ks = os.getAllKeys(range);
            var vs = os.getAll(range);
            ks.onerror = function () { bad(ks.error); };
            vs.onerror = function () { bad(vs.error); };
            vs.onsuccess = function () { ok([ks.result, vs.result]); };
        });
        var keys = got[0];
        var vals = got[1];
        var total = 4;
        for (var i = 0; i < keys.length; i++) total += 9 + keys[i][1].byteLength + vals[i].b.length;
        var base = _malloc(total);
        if (!base) throw new Error("out of memory reading " + name);
        var dv = new DataView(HEAPU8.buffer);
        dv.setUint32(base, keys.length, true);
        var p = base + 4;
        for (var j = 0; j < keys.length; j++) {
            var k = new Uint8Array(keys[j][1]);
            var b = vals[j].b;
            dv.setUint32(p, k.length, true);
            dv.setUint32(p + 4, b.length, true);
            HEAPU8[p + 8] = vals[j].r;
            HEAPU8.set(k, p + 9);
            HEAPU8.set(b, p + 9 + k.length);
            p += 9 + k.length + b.length;
        }
        return base;
    } catch (e) {
        W.error = W.text(e);
        return 0;
    }
});

EM_JS(void, aiml_db_web_js_change, (const char* store, const char* key, uint32_t key_len,
                                    const void* val, uint32_t val_len, int kind), {
    var c = { s: UTF8ToString(store), k: null, v: null };
    if (kind !== 3) c.k = HEAPU8.slice(key, key + key_len);
    if (kind < 2) c.v = { b: HEAPU8.slice(val, val + val_len), r: kind };
    globalThis.aimlDbWeb.add(c);
});

EM_ASYNC_JS(int32_t, aiml_db_web_js_flush, (), {
    var W = globalThis.aimlDbWeb;
    return await new Promise(function (ok) { W.waiters.push(ok); W.flush(); });
});

EM_JS(char*, aiml_db_web_js_error, (), {
    var t = globalThis.aimlDbWeb.error;
    var n = lengthBytesUTF8(t) + 1;
    var p = _malloc(n);
    stringToUTF8(t, p, n);
    return p;
});

uint8_t* aiml_db_web_load(const char* store) {
    aiml_db_web_js_init();
    return aiml_db_web_js_load(store);
}
void aiml_db_web_put(const char* store, const char* key, uint32_t key_len,
                     const void* val, uint32_t val_len, bool blob) {
    aiml_db_web_js_change(store, key, key_len, val, val_len, blob ? 1 : 0);
}
void aiml_db_web_del(const char* store, const char* key, uint32_t key_len) {
    aiml_db_web_js_change(store, key, key_len, nullptr, 0, 2);
}
void aiml_db_web_clear(const char* store) {
    aiml_db_web_js_change(store, nullptr, 0, nullptr, 0, 3);
}
int32_t aiml_db_web_flush() {
    aiml_db_web_js_init();
    return aiml_db_web_js_flush();
}
char* aiml_db_web_error() {
    aiml_db_web_js_init();
    return aiml_db_web_js_error();
}
#endif
