/* The script a website embeds (docs/details/WEB-WIDGET.md): the chat's bubble, and nothing
 * else until it is pressed, when it loads the panel from the daemon this script came from.
 * It draws inside a shadow root, so neither the site's styles nor the widget's reach the other.
 *
 *   <script src="https://chat.example.com/widget/v1/widget.js" async
 *           data-workspace="Acme" data-color="#0b6e4f"></script>
 *
 * PANEL_JS and PANEL_CSS are the build's (tools/build/widget.sh): the panel's two files, each
 * named by its own hash. */
(() => {
  const me = document.currentScript;
  if (!me || !me.src || document.querySelector("openchime-widget")) return;
  const base = new URL(".", me.src).href;
  const workspace = (me.dataset.workspace || "").trim();

  /* The site's colour, and the text on it: black or white, whichever is read more easily, which
   * is never under 4.5 to 1 whatever the colour. One that is no #rrggbb is passed over. */
  const hex = /^#([0-9a-f]{3}|[0-9a-f]{6})$/i.test(me.dataset.color || "") ? me.dataset.color.slice(1) : "006ce0";
  const full = hex.length === 3 ? hex.replace(/./g, "$&$&") : hex;
  const light = [0, 2, 4].map((i) => parseInt(full.slice(i, i + 2), 16) / 255)
    .map((v) => (v <= 0.04045 ? v / 12.92 : ((v + 0.055) / 1.055) ** 2.4))
    .reduce((sum, v, i) => sum + v * [0.2126, 0.7152, 0.0722][i], 0);
  const color = "#" + full, ink = 1.05 / (light + 0.05) >= (light + 0.05) / 0.05 ? "#ffffff" : "#000000";

  const host = document.createElement("openchime-widget");
  const root = host.attachShadow({ mode: "open" });
  /* A constructed sheet, which a site's Content-Security-Policy does not stop. */
  const sheet = new CSSStyleSheet();
  sheet.replaceSync(`
    :host { all: initial !important; display: block !important; }
    .bubble { position: fixed; right: 20px; bottom: 20px; z-index: 2147483000; width: 56px; height: 56px; padding: 0;
      border: 2px solid #fff; border-radius: 50%; background: ${color}; color: ${ink}; cursor: pointer; box-shadow: 0 2px 10px rgba(0,0,0,.35); }
    .bubble:focus-visible { outline: 3px solid #006ce0; outline-offset: 3px; }
    .bubble svg { display: block; margin: auto; }
    .bubble[aria-busy=true] { cursor: progress; }
    .dot { position: absolute; top: 0; right: 0; width: 12px; height: 12px; border: 2px solid #fff; border-radius: 50%; background: #d91515; }
    .failed { position: fixed; right: 20px; bottom: 88px; z-index: 2147483000; max-width: 260px; padding: 10px 14px; border-radius: 8px;
      background: #fff; color: #0f141a; font: 14px/20px sans-serif; box-shadow: 0 2px 10px rgba(0,0,0,.35); }
    [hidden] { display: none !important; }`);
  root.adoptedStyleSheets = [sheet];

  const bubble = document.createElement("button");
  bubble.type = "button";
  bubble.className = "bubble";
  bubble.innerHTML = '<svg width="28" height="28" viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="2"' +
    ' stroke-linejoin="round" aria-hidden="true"><path d="M4 4h16v12H10l-4 4v-4H4z"/></svg><span class="dot" hidden></span>';
  const dot = bubble.lastChild;
  const failed = document.createElement("div");
  failed.className = "failed";
  failed.setAttribute("role", "alert");
  failed.hidden = true;
  root.append(bubble, failed);

  let panel = null, shown = false, tries = 0;
  const label = () => {
    bubble.setAttribute("aria-label", (shown ? "Close the chat" : workspace ? "Chat with " + workspace : "Chat with us") + (dot.hidden ? "" : ", new reply"));
    bubble.setAttribute("aria-expanded", String(shown));
  };
  const show = (on) => {
    shown = on;
    if (on) dot.hidden = true;
    panel.show(on);
    label();
    if (!on) bubble.focus();
  };
  bubble.addEventListener("click", async () => {
    if (panel) return show(!shown);
    if (bubble.getAttribute("aria-busy") === "true") return;
    bubble.setAttribute("aria-busy", "true");
    failed.hidden = true;
    try {
      /* An address of its own each time: a browser keeps a module that failed to load as failed. */
      const { mount } = await import(base + PANEL_JS + (tries ? "?again=" + tries : ""));
      panel = await mount({ root, base, css: base + PANEL_CSS, workspace, color, ink, close: () => show(false),
        news: () => { if (!shown) { dot.hidden = false; label(); } } });
      show(true);
    } catch (e) {
      tries++;
      failed.textContent = "The chat could not be loaded. Press the button to try again.";
      failed.hidden = false;
    }
    bubble.setAttribute("aria-busy", "false");
  });
  label();

  const add = () => document.body.append(host);
  if (document.body) add(); else document.addEventListener("DOMContentLoaded", add);
})();
