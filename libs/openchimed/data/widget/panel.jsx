/* The chat's panel (docs/details/WEB-WIDGET.md §8), loaded by widget.js the first time its bubble
 * is pressed: React with Cloudscape, the one part of OpenChime that is (ARCH-144). */
import React, { useEffect, useLayoutEffect, useRef, useState } from "react";
import { createRoot } from "react-dom/client";
import Button from "@cloudscape-design/components/button";
import Textarea from "@cloudscape-design/components/textarea";
import { openChat, TEXT_MAX } from "./session.js";
import "./panel.css";

/* A message's text as written, with its web addresses as links. */
const said = (text) => text.split(/(https?:\/\/[^\s<>"]*[^\s<>"'.,;:!?)\]])/).map((part, i) =>
  (i % 2 ? <a key={i} href={part} target="_blank" rel="noopener noreferrer nofollow">{part}</a> : part));

/* Nobody is there: when somebody will be, by the visitor's own clock, and a place to leave an address. */
function Away({ chat }) {
  const [email, setEmail] = useState("");
  const good = /^[^\s@]+@[^\s@]+\.[^\s@]+$/.test(email.trim());
  const opens = chat.away.opens && new Intl.DateTimeFormat(undefined, { weekday: "long", hour: "numeric", minute: "2-digit" }).format(chat.away.opens);
  return (
    <div className="away">
      <p>{opens ? "We\u2019ll reply after " + opens + "." : "Nobody is here right now. We\u2019ll reply as soon as we are back."}</p>
      {chat.away.email && (
        <form onSubmit={(e) => { e.preventDefault(); if (good) chat.leave(email.trim()); }}>
          <label>Your email address, if you would like the reply there
            <input type="email" autoComplete="email" maxLength={254} value={email} onChange={(e) => setEmail(e.target.value)} />
          </label>
          <Button disabled={!good} formAction="submit">Send address</Button>
        </form>
      )}
    </div>
  );
}

function Panel({ chat, workspace, color, ink, close, shown }) {
  const [text, setText] = useState("");
  const box = useRef(null), log = useRef(null), atEnd = useRef(true);
  const long = [...text].length > TEXT_MAX;
  const fill = { background: { default: color, hover: color, active: color }, color: { default: ink, hover: ink, active: ink },
    borderColor: { default: color, hover: color, active: color } };
  useEffect(() => { if (shown) box.current.focus(); }, [shown]);
  useLayoutEffect(() => { if (atEnd.current) log.current.scrollTop = log.current.scrollHeight; });
  const last = chat.messages[chat.messages.length - 1];
  const send = () => {
    if (!text.trim() || long) return;
    atEnd.current = true;
    chat.send(text.trim());
    setText("");
    box.current.focus();
  };
  return (
    <section className="panel" role="dialog" aria-label={workspace ? "Chat with " + workspace : "Chat with us"} hidden={!shown}
      onKeyDown={(e) => { if (e.key === "Escape") { e.stopPropagation(); close(); } }}>
      <header>
        <h2>{workspace || "Chat with us"}</h2>
        <Button variant="icon" iconName="close" ariaLabel="Close the chat" onClick={close} />
      </header>
      <div className="log" role="log" aria-label="Messages" tabIndex={0} ref={log}
        onScroll={(e) => { const l = e.currentTarget; atEnd.current = l.scrollHeight - l.scrollTop - l.clientHeight < 40; }}>
        {!chat.messages.length && !chat.outbox.length && <p className="note">Write to us here. You will see the answer in this chat.</p>}
        {chat.messages.map((m) => (
          <div key={m.id} className={m.mine ? "said mine" : "said"}>
            <span className="who">{m.mine ? "You" : m.from}</span>
            <p style={m.mine ? { background: color, color: ink } : undefined}>{said(m.text)}</p>
          </div>
        ))}
        {chat.outbox.map((o) => (
          <div key={"o" + o.n} className="said mine out">
            <span className="who">You</span>
            <p style={{ background: color, color: ink }}>{said(o.text)}</p>
            {o.state === "failed"
              ? <span className="why">{o.why} <Button variant="inline-link" onClick={() => chat.resend(o)}>Send again</Button></span>
              : <span className="who">Sending…</span>}
          </div>
        ))}
        {chat.away && last && last.mine && !chat.outbox.length && <Away chat={chat} />}
      </div>
      <div className="lost" role="status">
        {chat.link === "lost" && <>
          <span>{chat.busy ? "Too many requests: wait a minute." : "The connection was lost."}</span>
          <Button onClick={chat.connect}>Try again</Button>
        </>}
      </div>
      <footer>
        <Textarea ref={box} ariaLabel="Message" placeholder="Write a message" rows={2} value={text} invalid={long}
          onChange={({ detail }) => setText(detail.value)}
          onKeyDown={(e) => { const d = e.detail; if (d.key === "Enter" && !d.shiftKey && !d.isComposing) { e.preventDefault(); send(); } }} />
        <div className="send">
          <span role="alert">{long && "A message is at most 4,000 characters."}</span>
          <Button variant="primary" disabled={!text.trim() || long} onClick={send} style={text.trim() && !long ? { root: fill } : undefined}>Send</Button>
        </div>
      </footer>
    </section>
  );
}

/* The panel put into the bubble's shadow root, its styles there first. */
export async function mount({ root, base, css, workspace, color, ink, close, news }) {
  const link = document.createElement("link"), place = document.createElement("div");
  link.rel = "stylesheet";
  link.href = css;
  const styled = new Promise((done, failed) => { link.onload = done; link.onerror = () => { link.remove(); failed(new Error("no styles")); }; });
  root.append(link);
  await styled;
  root.append(place);
  /* Cloudscape marks the page while the keyboard is in use and shows focus by it; here, the host. */
  const keyed = (on) => (on ? root.host.setAttribute("data-awsui-focus-visible", "true") : root.host.removeAttribute("data-awsui-focus-visible"));
  root.addEventListener("keydown", () => keyed(true), true);
  root.addEventListener("pointerdown", () => keyed(false), true);
  const view = createRoot(place);
  let shown = false, chat = null;
  const draw = () => { if (chat) view.render(<Panel {...{ chat, workspace, color, ink, close, shown }} />); };
  chat = openChat(base, draw, news);
  return { show: (on) => { shown = on; draw(); } };
}
