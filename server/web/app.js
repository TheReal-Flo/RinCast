// RinCast account site: sign in / register, link a headset with its code,
// manage linked PCs and headsets and the account. No framework, no build step.

const app = document.getElementById("app");
const nav = document.getElementById("nav");

const session = {
  get access() { return localStorage.getItem("rc.access"); },
  get refresh() { return localStorage.getItem("rc.refresh"); },
  set(tokens) {
    localStorage.setItem("rc.access", tokens.accessToken);
    localStorage.setItem("rc.refresh", tokens.refreshToken);
  },
  clear() {
    localStorage.removeItem("rc.access");
    localStorage.removeItem("rc.refresh");
  },
  get signedIn() { return !!this.refresh; },
};

async function api(path, { method = "GET", body, auth = true } = {}) {
  const doFetch = () => fetch(`/api/v1${path}`, {
    method,
    headers: {
      "Content-Type": "application/json",
      ...(auth && session.access ? { Authorization: `Bearer ${session.access}` } : {}),
    },
    body: body ? JSON.stringify(body) : undefined,
  });
  let res;
  try {
    res = await doFetch();
    if (res.status === 401 && auth && session.refresh) {
      const r = await fetch("/api/v1/auth/refresh", {
        method: "POST",
        headers: { "Content-Type": "application/json" },
        body: JSON.stringify({ refreshToken: session.refresh }),
      });
      if (r.ok) {
        session.set(await r.json());
        res = await doFetch();
      } else {
        session.clear();
        go("/login");
        throw new Error("You've been signed out. Sign in again.");
      }
    }
  } catch (e) {
    if (e instanceof TypeError) throw new Error("Can't reach the server. Check your connection and try again.");
    throw e;
  }
  const data = await res.json().catch(() => ({}));
  if (!res.ok) throw new Error(data.message || `The server couldn't do that (error ${res.status}).`);
  return data;
}

const h = (html) => {
  const t = document.createElement("template");
  t.innerHTML = html.trim();
  return t.content;
};
const esc = (s) => String(s ?? "").replace(/[&<>"']/g, (c) => ({ "&": "&amp;", "<": "&lt;", ">": "&gt;", '"': "&quot;", "'": "&#39;" }[c]));

const icon = {
  pc: `<svg viewBox="0 0 24 24" aria-hidden="true"><rect x="3" y="4" width="18" height="12" rx="2"/><path d="M9 20h6M12 16v4"/></svg>`,
  headset: `<svg viewBox="0 0 24 24" aria-hidden="true"><path d="M3 9.5A3.5 3.5 0 016.5 6h11A3.5 3.5 0 0121 9.5v4a3.5 3.5 0 01-3.5 3.5h-2.7l-1.9-2.6h-1.8L9.2 17H6.5A3.5 3.5 0 013 13.5z"/></svg>`,
  plus: `<svg viewBox="0 0 24 24" aria-hidden="true"><path d="M12 5v14M5 12h14"/></svg>`,
};

// Each new page slides in once; a page filling in its own data doesn't.
let shownPath = null;
function setPage(title, content) {
  document.title = title ? `${title} - RinCast` : "RinCast";
  app.replaceChildren(content);
  const path = location.pathname + location.search;
  if (shownPath !== path) {
    shownPath = path;
    app.classList.remove("enter");
    void app.offsetWidth;
    app.classList.add("enter");
  }
}

// Work a page keeps doing while it's open (refreshing devices) stops when you leave it.
let pageTimer = null;
let pageRefresh = null;
function stopPageWork() {
  clearInterval(pageTimer);
  pageTimer = null;
  pageRefresh = null;
}

function go(path) {
  history.pushState({}, "", path);
  render(true);
}

document.addEventListener("click", (e) => {
  const a = e.target.closest("a[data-link]");
  if (a && a.origin === location.origin && !e.metaKey && !e.ctrlKey && !e.shiftKey) {
    e.preventDefault();
    go(a.pathname + a.search);
  }
});
window.addEventListener("popstate", () => render(false));

const confirmDialog = document.getElementById("confirm");
function confirmAction(title, text, action, { tone = "danger" } = {}) {
  document.getElementById("confirmTitle").textContent = title;
  document.getElementById("confirmText").textContent = text;
  const yes = document.getElementById("confirmYes");
  yes.textContent = action;
  yes.className = `btn ${tone}`;
  confirmDialog.returnValue = "";
  confirmDialog.showModal();
  return new Promise((resolve) => {
    yes.onclick = () => confirmDialog.close("yes");
    document.getElementById("confirmNo").onclick = () => confirmDialog.close("no");
    confirmDialog.addEventListener("close", () => resolve(confirmDialog.returnValue === "yes"), { once: true });
  });
}
// Clicking outside the dialog cancels it.
confirmDialog.addEventListener("click", (e) => {
  if (e.target === confirmDialog) {
    const r = confirmDialog.getBoundingClientRect();
    if (e.clientX < r.left || e.clientX > r.right || e.clientY < r.top || e.clientY > r.bottom) confirmDialog.close("no");
  }
});

// Shows a button as busy until the work is done.
async function working(btn, work) {
  btn.disabled = true;
  btn.classList.add("working");
  try {
    return await work();
  } finally {
    btn.disabled = false;
    btn.classList.remove("working");
  }
}

function showError(el, message) {
  el.textContent = message;
  el.classList.remove("shake");
  void el.offsetWidth;
  if (message) el.classList.add("shake");
}

function renderNav() {
  const here = location.pathname;
  const cur = (p) => (here === p || (p === "/account" && here === "/") ? 'aria-current="page"' : "");
  nav.replaceChildren(session.signedIn
    ? h(`<a href="/account" data-link ${cur("/account")}>Devices</a>
         <a href="/link" data-link ${cur("/link")}>Link a headset</a>
         <a href="/settings" data-link ${cur("/settings")}>Account</a>
         <button id="signout">Sign out</button>`)
    : h(`<a href="/login" data-link ${cur("/login")}>Sign in</a>
         <a href="/register" data-link ${cur("/register")}>Create account</a>`));
  const so = document.getElementById("signout");
  if (so) so.onclick = async () => {
    try { await api("/auth/logout", { method: "POST", body: { refreshToken: session.refresh }, auth: false }); } catch {}
    session.clear();
    go("/login");
  };
}

// Details that arrive after the page may have rendered.
function fillOperatorDetails() {
  document.querySelectorAll("[data-download]").forEach((el) => {
    if (info.downloadUrl) el.replaceChildren(h(`<a href="${esc(info.downloadUrl)}">the RinCast releases page</a>`));
  });
  document.querySelectorAll("[data-legal-note]").forEach((el) => {
    const links = [];
    if (info.termsUrl) links.push(`the <a href="${esc(info.termsUrl)}">Terms of Service</a>`);
    if (info.privacyUrl) links.push(`the <a href="${esc(info.privacyUrl)}">Privacy Policy</a>`);
    el.innerHTML = info.termsUrl ? `By creating an account, you agree to ${links.join(" and ")}.`
      : info.privacyUrl ? `How your data is handled: ${links[0]}.` : "";
    el.hidden = !links.length;
  });
  document.querySelectorAll("[data-reset-help]").forEach((el) => {
    el.textContent = info.contact ? `Forgot your password? Ask the server's operator: ${info.contact}.` : "Forgot your password? Whoever runs this server can reset it.";
  });
}

// Links the operator set (privacy policy, terms, legal notice), if this server has them.
let info = {};
async function loadInfo() {
  try {
    const r = await fetch("/api/v1/info");
    if (!r.ok) return;
    info = await r.json();
    document.documentElement.dataset.signups = info.allowSignups === false ? "closed" : "open";
    const foot = document.getElementById("footLinks");
    if (info.privacyUrl) foot.append(h(`<a href="${esc(info.privacyUrl)}">Privacy</a>`));
    if (info.termsUrl) foot.append(h(`<a href="${esc(info.termsUrl)}">Terms</a>`));
    if (info.imprintUrl) foot.append(h(`<a href="${esc(info.imprintUrl)}">Legal notice</a>`));
    if (info.downloadUrl) foot.append(h(`<a href="${esc(info.downloadUrl)}">Download RinCast</a>`));
    fillOperatorDetails();
  } catch {}
}

const field = (id, label, input, hint = "") => `
  <div class="field">
    <label for="${id}" data-name="${label.replace(/<[^>]+>/g, "").replace(/\s*\(optional\)/, "")}">${label}</label>
    ${input}
    ${hint ? `<div class="field-hint" id="${id}Hint">${hint}</div>` : ""}
  </div>`;

function formPage({ title, sub, fields, submit, alt, className = "narrow auth", after = "", onSubmit }) {
  setPage(title, h(`
    <form class="${className}" novalidate>
      <h1>${title}</h1>
      <p class="sub">${sub}</p>
      ${fields}
      <div class="error" role="alert" id="formError"></div>
      <button class="btn primary large" type="submit">${submit}</button>
      ${alt ? `<div class="alt">${alt}</div>` : ""}
      ${after}
    </form>`));
  const form = app.querySelector("form");
  const err = form.querySelector(".error");
  const btn = form.querySelector("button[type=submit]");
  form.querySelector("input")?.focus();
  form.querySelectorAll("input").forEach((i) => i.addEventListener("input", () => i.removeAttribute("aria-invalid")));
  form.onsubmit = async (e) => {
    e.preventDefault();
    err.textContent = "";
    form.querySelectorAll("input").forEach((i) => i.removeAttribute("aria-invalid"));
    // Say what's wrong with the first invalid field, in words.
    for (const input of form.querySelectorAll("input")) {
      if (!input.checkValidity()) {
        input.setAttribute("aria-invalid", "true");
        input.setAttribute("aria-describedby", "formError");
        const label = form.querySelector(`label[for="${input.id}"]`)?.dataset.name || "This field";
        showError(err, input.validity.valueMissing ? `${label} is required.`
          : input.validity.typeMismatch ? "Enter a valid email address."
          : input.validity.tooShort ? `${label} needs at least ${input.minLength} characters.`
          : `Check ${label.toLowerCase()}.`);
        input.focus();
        return;
      }
    }
    try {
      await working(btn, () => onSubmit(Object.fromEntries(new FormData(form)), form));
    } catch (ex) {
      showError(err, ex.message);
    }
  };
}

function loginPage() {
  const next = new URLSearchParams(location.search).get("next") || "/account";
  formPage({
    title: "Sign in",
    sub: "Reach your PCs from any network. On your own network, RinCast works without an account.",
    fields:
      field("email", "Email", `<input id="email" name="email" type="email" autocomplete="email" required>`) +
      field("password", "Password", `<input id="password" name="password" type="password" autocomplete="current-password" required>`),
    submit: "Sign in",
    alt: `<span>New to RinCast? <a href="/register${esc(location.search)}" data-link>Create an account</a></span>
          <span data-reset-help>Forgot your password? Whoever runs this server can reset it.</span>`,
    onSubmit: async (v) => {
      session.set(await api("/auth/login", { method: "POST", body: { ...v, deviceKind: "web" }, auth: false }));
      go(next);
    },
  });
}

function registerPage() {
  if (info.allowSignups === false) {
    setPage("Create an account", h(`
      <div class="narrow auth">
        <h1>Sign-ups are closed</h1>
        <p class="sub">This server isn't taking new accounts. On your own network, RinCast works without one. To reach your PCs from other networks, you can run your own server.</p>
        <a class="btn" href="/login" data-link>Sign in</a>
      </div>`));
    return;
  }
  const next = new URLSearchParams(location.search).get("next") || "/account";
  formPage({
    title: "Create an account",
    sub: "One account for your PCs and headsets. There's no email to confirm, so remember your password.",
    fields:
      field("name", `Name <span class="optional">(optional)</span>`, `<input id="name" name="name" autocomplete="nickname" maxlength="60">`) +
      field("email", "Email", `<input id="email" name="email" type="email" autocomplete="email" required>`) +
      field("password", "Password", `<input id="password" name="password" type="password" autocomplete="new-password" minlength="8" required aria-describedby="passwordHint">`, "At least 8 characters."),
    submit: "Create account",
    alt: `<span>Already have an account? <a href="/login${esc(location.search)}" data-link>Sign in</a></span>
          <span data-legal-note hidden></span>`,
    onSubmit: async (v) => {
      session.set(await api("/auth/register", { method: "POST", body: { ...v, deviceKind: "web" }, auth: false }));
      go(next);
    },
  });
}

// Codes are 8 characters in two groups; the hyphen goes in by itself.
function formatCode(value) {
  const raw = value.toUpperCase().replace(/[^A-Z0-9]/g, "").slice(0, 8);
  return raw.length > 4 ? `${raw.slice(0, 4)}-${raw.slice(4)}` : raw;
}

function linkPage() {
  const params = new URLSearchParams(location.search);
  if (!session.signedIn) {
    go(`/login?next=${encodeURIComponent("/link" + location.search)}`);
    return;
  }
  formPage({
    title: "Link a headset",
    sub: "Open RinCast on your headset and choose Sign in. Then enter the code it shows.",
    fields: field("code", "Code from your headset",
      `<input class="code" id="code" name="code" maxlength="9" autocomplete="off" autocapitalize="characters" spellcheck="false" placeholder="XXXX-XXXX" required value="${esc(formatCode(params.get("code") || ""))}">`),
    submit: "Continue",
    after: `<p class="where">${icon.headset}<span>The code stays on the headset's screen for a few minutes. If it's gone, choose Sign in again for a new one.</span></p>`,
    onSubmit: async (v) => {
      const found = await api(`/device/lookup?code=${encodeURIComponent(v.code)}`);
      const name = found.deviceName || "this headset";
      if (!(await confirmAction(`Link ${name}?`, "It can then connect to the PCs on your account. Only link a headset that's yours.", "Link headset", { tone: "primary" }))) return;
      await api("/device/approve", { method: "POST", body: { userCode: v.code } });
      setPage("Headset linked", h(`
        <div class="narrow success" role="status">
          <svg class="check" viewBox="0 0 72 72" aria-hidden="true"><circle cx="36" cy="36" r="34"/><path d="M23 37l9 9 17-19"/></svg>
          <h1>${esc(found.deviceName || "Your headset")} is linked</h1>
          <p class="sub">Put it on. Your PCs appear on its home screen in a moment.</p>
          <a class="btn" href="/account" data-link>View devices</a>
        </div>`));
      app.focus();
    },
  });
  const code = document.getElementById("code");
  code.addEventListener("input", () => {
    const at = code.selectionStart === code.value.length;
    code.value = formatCode(code.value);
    if (at) code.setSelectionRange(code.value.length, code.value.length);
  });
}

function ago(ts) {
  const s = (Date.now() - new Date(ts).getTime()) / 1000;
  if (s < 90) return "just now";
  if (s < 3600) return `${Math.round(s / 60)} min ago`;
  if (s < 86400) { const n = Math.round(s / 3600); return `${n} hour${n === 1 ? "" : "s"} ago`; }
  const n = Math.round(s / 86400);
  return `${n} day${n === 1 ? "" : "s"} ago`;
}
const known = (ts) => ts && new Date(ts).getFullYear() > 2000;

function errorCard(title, message, retry) {
  setPage(title, h(`
    <div class="narrow">
      <h1>${esc(title)}</h1>
      <div class="notice bad" role="alert">${esc(message)}</div>
      <button class="btn" id="retry">Try again</button>
    </div>`));
  document.getElementById("retry").onclick = retry;
}

const skeletonRows = (n) => Array.from({ length: n }, () =>
  `<li class="row skeleton" aria-hidden="true"><span class="glyph"></span><span class="meta"><span class="bar"></span><span class="bar"></span></span></li>`).join("");

async function accountPage() {
  if (!session.signedIn) return go("/login");
  setPage("Devices", h(`
    <div>
      <div class="head">
        <div><h1>Devices</h1><p class="sub" id="who" role="status">Loading your devices…</p></div>
        <a class="btn primary" href="/link" data-link>${icon.plus}Link a headset</a>
      </div>
      <div class="error page-error" role="alert" id="pageError"></div>
      <section class="group" aria-labelledby="pcsTitle">
        <div class="group-head"><h2 id="pcsTitle">PCs</h2><span class="count" id="pcsCount"></span></div>
        <ul class="list" id="pcs" aria-busy="true">${skeletonRows(2)}</ul>
      </section>
      <section class="group" aria-labelledby="hsTitle">
        <div class="group-head"><h2 id="hsTitle">Headsets</h2><span class="count" id="hsCount"></span></div>
        <ul class="list" id="headsets" aria-busy="true">${skeletonRows(1)}</ul>
      </section>
    </div>`));

  const lastState = new Map();
  let removing = false;

  const pcState = (pc) => (pc.busy ? "busy" : pc.online ? "on" : "off");
  const stateLabel = { on: "Online", busy: "In use", off: "Offline" };

  const pcRow = (pc) => {
    const st = pcState(pc);
    const changed = lastState.has(pc.id) && lastState.get(pc.id) !== st;
    lastState.set(pc.id, st);
    const detail = [pc.gpu, pc.os, pc.online ? "" : known(pc.lastSeenAt) ? `Last seen ${ago(pc.lastSeenAt)}` : ""].filter(Boolean).map(esc).join(" · ");
    return `
      <li class="row is-${st}${changed ? " changed" : ""}">
        <span class="glyph">${icon.pc}</span>
        <div class="meta">
          <div class="title"><span class="name">${esc(pc.name || "PC")}</span><span class="state ${st}">${stateLabel[st]}</span></div>
          ${detail ? `<div class="detail" title="${detail}">${detail}</div>` : ""}
        </div>
        <button class="btn small quiet" data-pc="${esc(pc.id)}" data-name="${esc(pc.name || "this PC")}" aria-label="Remove ${esc(pc.name || "PC")}">Remove</button>
      </li>`;
  };
  const hsRow = (hs) => `
      <li class="row">
        <span class="glyph">${icon.headset}</span>
        <div class="meta">
          <div class="title"><span class="name">${esc(hs.name || "Headset")}</span></div>
          <div class="detail">${esc(hs.model || "Headset")} · linked ${ago(hs.createdAt)}</div>
        </div>
        <button class="btn small quiet" data-hs="${esc(hs.id)}" data-name="${esc(hs.name || "this headset")}" aria-label="Remove ${esc(hs.name || "headset")}">Remove</button>
      </li>`;

  const count = (n, one, many) => (n ? `${n} ${n === 1 ? one : many}` : "");

  async function load({ quiet = false } = {}) {
    let me, pcs, headsets;
    try {
      [me, { pcs }, { headsets }] = await Promise.all([api("/me"), api("/pcs"), api("/headsets")]);
    } catch (e) {
      if (!session.signedIn || !document.getElementById("pcs")) return;
      if (quiet) return; // a background refresh failing leaves what's on screen
      stopPageWork();
      errorCard("Devices", e.message, accountPage);
      return;
    }
    if (!app.contains(document.getElementById("pcs"))) return; // left the page meanwhile
    document.getElementById("who").textContent = `Signed in as ${me.name || me.email}.`;
    document.getElementById("pcsCount").textContent = count(pcs.length, "PC", "PCs");
    document.getElementById("hsCount").textContent = count(headsets.length, "headset", "headsets");
    const pcList = document.getElementById("pcs");
    const hsList = document.getElementById("headsets");
    pcList.removeAttribute("aria-busy");
    hsList.removeAttribute("aria-busy");
    pcList.replaceChildren(h(pcs.length ? pcs.map(pcRow).join("") : `
      <li class="empty"><span class="glyph">${icon.pc}</span>
        <div><strong>No PCs yet</strong>Install RinCast Streamer on your PC and sign in there with this account.</div></li>`));
    hsList.replaceChildren(h(headsets.length ? headsets.map(hsRow).join("") : `
      <li class="empty"><span class="glyph">${icon.headset}</span>
        <div><strong>No headsets yet</strong>Open RinCast on your headset, choose Sign in, then <a href="/link" data-link>enter its code</a>.</div></li>`));
    wire("[data-pc]", "Headsets can't reach it over the internet until you sign in on it again.", (b) => `/pcs/${b.dataset.pc}`);
    wire("[data-hs]", "It's signed out and has to link again to reach your PCs.", (b) => `/headsets/${b.dataset.hs}`);
  }

  const wire = (selector, text, path) => app.querySelectorAll(selector).forEach((b) => (b.onclick = async () => {
    if (!(await confirmAction(`Remove ${b.dataset.name}?`, text, "Remove"))) return;
    const row = b.closest(".row");
    const err = document.getElementById("pageError");
    err.textContent = "";
    removing = true;
    try {
      await working(b, () => api(path(b), { method: "DELETE" }));
      row.classList.add("leaving");
      await new Promise((r) => setTimeout(r, matchMedia("(prefers-reduced-motion: reduce)").matches ? 0 : 260));
      await load();
    } catch (e) {
      showError(err, e.message);
    } finally {
      removing = false;
    }
  }));

  await load();
  // Online status changes while the page is open, so keep it current.
  stopPageWork();
  pageRefresh = () => { if (!removing && !confirmDialog.open) load({ quiet: true }); };
  pageTimer = setInterval(() => { if (document.visibilityState === "visible") pageRefresh(); }, 20000);
}

async function settingsPage() {
  if (!session.signedIn) return go("/login");
  setPage("Account", h(`<div><h1>Account</h1><p class="sub" role="status">Loading…</p></div>`));
  let me;
  try {
    me = await api("/me");
  } catch (e) {
    if (session.signedIn) errorCard("Account", e.message, settingsPage);
    return;
  }
  const initial = (me.name || me.email || "?").trim().charAt(0).toUpperCase();
  setPage("Account", h(`
    <div>
      <div class="head">
        <div>
          <h1>Account</h1>
          <div class="who">
            <span class="avatar" aria-hidden="true">${esc(initial)}</span>
            <div>${me.name ? `<div class="who-name">${esc(me.name)}</div><div class="who-email">${esc(me.email)}</div>` : `<div class="who-name">${esc(me.email)}</div>`}</div>
          </div>
        </div>
      </div>

      <section class="section" aria-labelledby="pwTitle">
        <div>
          <h2 id="pwTitle">Password</h2>
          <p class="sub">Changing it signs out your other devices. They need to sign in again.</p>
        </div>
        <form id="passwordForm" novalidate>
          ${field("currentPassword", "Current password", `<input id="currentPassword" name="currentPassword" type="password" autocomplete="current-password" required>`)}
          ${field("newPassword", "New password", `<input id="newPassword" name="newPassword" type="password" autocomplete="new-password" minlength="8" required aria-describedby="newPasswordHint">`, "At least 8 characters.")}
          <div class="error" role="alert" id="passwordError"></div>
          <div class="done" role="status" id="passwordDone"></div>
          <button class="btn" id="passwordBtn">Change password</button>
        </form>
      </section>

      <section class="section" aria-labelledby="dataTitle">
        <div>
          <h2 id="dataTitle">Your data</h2>
          <p class="sub">Download what this server stores about you, as a JSON file.</p>
        </div>
        <div>
          <button class="btn" id="exportData">Download my data</button>
          <div class="error" role="alert" id="exportError"></div>
        </div>
      </section>

      <section class="section danger" aria-labelledby="delTitle">
        <div>
          <h2 id="delTitle">Delete account</h2>
          <p class="sub">Removes your account, PCs and headsets from this server. This can't be undone.</p>
        </div>
        <form id="deleteForm" novalidate>
          ${field("deletePassword", "Password", `<input id="deletePassword" name="password" type="password" autocomplete="current-password" required>`)}
          <div class="error" role="alert" id="deleteError"></div>
          <button class="btn danger" id="deleteBtn">Delete my account</button>
        </form>
      </section>
    </div>`));
  document.getElementById("passwordForm").onsubmit = async (e) => {
    e.preventDefault();
    const err = document.getElementById("passwordError");
    const done = document.getElementById("passwordDone");
    err.textContent = done.textContent = "";
    const v = Object.fromEntries(new FormData(e.target));
    if (!v.currentPassword) { showError(err, "Enter your current password."); return; }
    if ((v.newPassword || "").length < 8) { showError(err, "Use at least 8 characters for the new password."); return; }
    try {
      await working(document.getElementById("passwordBtn"), () => api("/me", { method: "PATCH", body: v }));
      e.target.reset();
      done.textContent = "Password changed. Your other devices have been signed out.";
    } catch (ex) {
      showError(err, ex.message);
    }
  };
  document.getElementById("exportData").onclick = async (ev) => {
    const err = document.getElementById("exportError");
    err.textContent = "";
    try {
      const data = await working(ev.currentTarget, () => api("/me/export"));
      const url = URL.createObjectURL(new Blob([JSON.stringify(data, null, 2)], { type: "application/json" }));
      const a = document.createElement("a");
      a.href = url;
      a.download = "rincast-account.json";
      a.click();
      URL.revokeObjectURL(url);
    } catch (e) {
      showError(err, e.message);
    }
  };
  document.getElementById("deleteForm").onsubmit = async (e) => {
    e.preventDefault();
    const err = document.getElementById("deleteError");
    const password = document.getElementById("deletePassword").value;
    err.textContent = "";
    if (!password) { showError(err, "Enter your password to delete the account."); return; }
    if (!(await confirmAction("Delete your account?", "Your PCs and headsets are signed out and everything is removed. This can't be undone.", "Delete account"))) return;
    try {
      await working(document.getElementById("deleteBtn"), () => api("/me", { method: "DELETE", body: { password } }));
      session.clear();
      go("/login");
    } catch (ex) {
      showError(err, ex.message);
    }
  };
}

function render(moveFocus) {
  stopPageWork();
  renderNav();
  queueMicrotask(fillOperatorDetails);
  const path = location.pathname;
  if (path === "/login") loginPage();
  else if (path === "/register") registerPage();
  else if (path === "/link") linkPage();
  else if (path === "/account") accountPage();
  else if (path === "/settings") settingsPage();
  else if (session.signedIn) accountPage();
  else loginPage();
  if (moveFocus && !app.contains(document.activeElement)) app.focus();
}

// Coming back to the tab shows current device status straight away.
document.addEventListener("visibilitychange", () => {
  if (document.visibilityState === "visible") pageRefresh?.();
});

render(false);
loadInfo().then(() => {
  // Only these depend on what the server says; never re-render a form someone is typing in.
  if (info.allowSignups === false && location.pathname === "/register") render(false);
});
