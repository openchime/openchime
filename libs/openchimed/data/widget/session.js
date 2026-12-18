/* A visitor's chat with the daemon (docs/details/WEB-WIDGET.md §2-5): its session, kept in the
 * page's storage; its messages, over the WebSocket, or by asking for them where a WebSocket
 * cannot be had; and what the visitor wrote, until the daemon says it is in the chat.
 *
 * Nothing here waits on a clock. A lost connection is taken up again at once, by the WebSocket
 * and then by polling; when neither answers it is said to be lost, and tried again when the
 * visitor asks, sends or comes back to the page, or the browser is online again. */

export const TEXT_MAX = 4000;   /* characters in a message (widget.h) */

export function openChat(base, changed, news) {
  const key = "openchime.widget." + new URL(base).host;
  const chat = {
    messages: [],   /* {id, from, text, ts, mine}, oldest first */
    outbox: [],     /* {n, text, email, state, why}: queued, sending, sent (taken, not seen back yet) or failed */
    link: "idle",   /* idle (no chat yet), connecting, on, lost */
    busy: false,    /* lost for asking too often */
    away: null,     /* {opens, email} while nobody is there: when somebody will be (ms, 0 unknown), and whether an address is wanted */
  };
  let token = null, last = 0, count = 0, turn = 0, socket = null;
  /* Storage may be refused to a page: then the chat lasts as long as the page. */
  try { token = localStorage.getItem(key); } catch (e) { /* none */ }
  const keep = (t) => {
    token = t;
    try { if (t) localStorage.setItem(key, t); else localStorage.removeItem(key); } catch (e) { /* none */ }
  };
  const ask = (path, body) => fetch(base + path, {
    method: body ? "POST" : "GET",
    headers: { ...(token && { Authorization: "Bearer " + token }), ...(body && { "Content-Type": "application/json" }) },
    body: body && JSON.stringify(body),
  }).catch(() => null);

  const fail = (o, why) => { o.state = "failed"; o.why = why; };
  const reason = (limited) => (limited ? "Too many messages: wait a minute, then send it again." : "This was not sent.");

  function lost(busy) {
    turn++;
    socket = null;
    chat.link = "lost";
    chat.busy = !!busy;
    for (const o of chat.outbox) if (o.state !== "sent") fail(o, reason(busy));
    changed();
  }

  /* The daemon does not know this session: the next message begins another. */
  function forget() {
    turn++;
    socket = null;
    keep(null);
    last = 0;
    chat.messages = [];
    chat.link = "idle";
    for (const o of chat.outbox) if (o.state === "sending") o.state = "queued";
    changed();
    flush();
  }

  function heard(m) {
    if (m.id <= last) return;
    last = m.id;
    chat.messages.push(m);
    if (m.mine) {
      /* Its own, in the chat: by its text, or the one under way, whose text the daemon changed. */
      let i = chat.outbox.findIndex((o) => o.state !== "queued" && o.text === m.text);
      if (i < 0) i = chat.outbox.findIndex((o) => o.state === "sending" || o.state === "sent");
      if (i >= 0) chat.outbox.splice(i, 1);
    } else {
      news();
    }
    changed();
    flush();
  }

  function connect() {
    if (!token || chat.link === "connecting" || chat.link === "on") return;
    const mine = ++turn;
    chat.link = "connecting";
    chat.busy = false;
    changed();
    let ws, ready = false;
    try { ws = new WebSocket(base.replace(/^http/, "ws") + "ws"); } catch (e) { poll(mine); return; }
    ws.onopen = () => ws.send(JSON.stringify({ type: "auth", token, after: last }));
    ws.onmessage = (e) => {
      for (const line of e.data.split("\n")) {
        if (mine !== turn || !line) continue;
        const o = JSON.parse(line);
        if (o.type === "message") {
          heard(o);
        } else if (o.type === "ready") {
          ready = true;
          chat.away = o.away || null;
          socket = ws;
          chat.link = "on";
          changed();
          flush();
        } else if (o.error === "unknown session") {
          forget();
        } else if (!ready) {
          lost(true);
        } else {
          const at = chat.outbox.find((x) => x.state === "sending");
          if (at) fail(at, reason(o.retry_after));
          changed();
          flush();
        }
      }
    };
    ws.onclose = () => {
      if (mine !== turn) return;
      socket = null;
      if (!ready) { poll(mine); return; }
      /* Whether the one under way arrived is seen in the chat, once back in it. */
      for (const o of chat.outbox) if (o.state === "sending") fail(o, reason());
      chat.link = "idle";
      connect();
    };
  }

  async function poll(mine) {
    chat.link = "on";
    changed();
    flush();
    /* Whether anybody is there, which a WebSocket is told as it signs in. */
    const s = await ask("session", { token });
    if (mine !== turn) return;
    const told = s && s.ok ? await s.json().catch(() => null) : null;
    if (mine !== turn) return;
    if (told) { chat.away = told.away || null; changed(); }
    while (mine === turn) {
      const r = await ask("poll?after=" + last);
      const got = r && r.ok ? await r.json().catch(() => null) : null;
      if (mine !== turn) return;
      if (r && r.status === 401) { forget(); return; }
      if (!got) { lost(r && r.status === 429); return; }
      got.messages.forEach(heard);
    }
  }

  /* One at a time, so an answer is about the one under way. */
  async function flush() {
    if (chat.outbox.some((o) => o.state === "sending")) return;
    const o = chat.outbox.find((x) => x.state === "queued");
    if (!o) return;
    if (token && chat.link !== "on") { connect(); return; }
    o.state = "sending";
    changed();
    if (!token) {
      /* The first message makes the visitor, so one who only looks is nobody to the daemon; who it
       * is, when the site says: its window.openchimeVisitor() gives {id_token} or {name, email}. */
      let who = null;
      try { who = typeof window.openchimeVisitor === "function" ? await window.openchimeVisitor() : null; } catch (e) { who = null; }
      const r = await ask("session", who && typeof who === "object" ? { id_token: who.id_token, name: who.name, email: who.email } : {});
      const made = r && r.ok ? await r.json().catch(() => null) : null;
      if (!made) { lost(r && r.status === 429); return; }
      keep(made.token);
      chat.away = made.away || null;
      o.state = "queued";
      connect();
      return;
    }
    const frame = o.email ? { type: "email", email: o.email } : { type: "message", text: o.text };
    if (socket) { socket.send(JSON.stringify(frame)); return; }
    const r = await ask("send", frame);
    if (o.state !== "sending") return;
    if (r && r.status === 401) { forget(); return; }
    if (r && r.ok) o.state = "sent"; else fail(o, reason(r && r.status === 429));
    changed();
    flush();
  }

  chat.send = (text) => { chat.outbox.push({ n: ++count, text, state: "queued" }); changed(); flush(); };
  /* Where a reply may be sent: in the chat as the daemon words it, for the team to read there. */
  chat.leave = (email) => {
    chat.away = { ...chat.away, email: false };
    chat.outbox.push({ n: ++count, text: "My email address is " + email, email, state: "queued" });
    changed();
    flush();
  };
  chat.resend = (o) => { o.state = "queued"; changed(); flush(); };
  chat.connect = connect;
  const back = () => { if (chat.link === "lost" && !document.hidden) connect(); };
  window.addEventListener("online", back);
  document.addEventListener("visibilitychange", back);
  connect();
  return chat;
}
