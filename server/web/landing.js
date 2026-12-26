// The landing page works without this. It adds what depends on the server and the visitor
// (real download links, the signed-in link) and the moving parts of the illustrations.

if (localStorage.getItem("rc.refresh")) {
  const account = document.getElementById("navAccount");
  account.textContent = "Your devices";
  account.href = "/account";
}

fetch("/api/v1/info")
  .then((r) => (r.ok ? r.json() : {}))
  .then((info) => {
    const foot = document.getElementById("footLinks");
    const link = (text, href) => {
      const a = document.createElement("a");
      a.textContent = text;
      a.href = href;
      foot.append(a);
    };
    if (info.privacyUrl) link("Privacy", info.privacyUrl);
    if (info.termsUrl) link("Terms", info.termsUrl);
    if (info.imprintUrl) link("Legal notice", info.imprintUrl);
    if (info.downloadUrl) {
      document.getElementById("notYet").hidden = true;
      document.querySelectorAll("[data-download]").forEach((a) => (a.href = info.downloadUrl));
      if (/github\.com/.test(info.downloadUrl)) {
        const repo = info.downloadUrl.replace(/\/releases.*$/, "");
        const nav = document.getElementById("navSource");
        nav.href = repo;
        nav.hidden = false;
        const open = document.getElementById("openSource");
        open.querySelector("a").href = repo;
        open.hidden = false;
      }
    }
  })
  .catch(() => {});

// The header gets a background once the page scrolls under it.
const top = document.getElementById("top");
const onScroll = () => top.classList.toggle("scrolled", scrollY > 24);
addEventListener("scroll", onScroll, { passive: true });
onScroll();

const reduced = matchMedia("(prefers-reduced-motion: reduce)").matches;
const wait = (ms) => new Promise((r) => setTimeout(r, ms));

// Runs fn(true/false) as an element comes into and goes out of view.
function whileVisible(el, fn, threshold = 0.25) {
  new IntersectionObserver(([e]) => fn(e.isIntersecting), { threshold }).observe(el);
}

// ---- hero ----
const world = document.getElementById("world");
const screen = document.getElementById("centerScreen");
const cursor = document.getElementById("cursor");
const ripple = document.getElementById("ripple");
const laser = document.getElementById("laser");
const tiles = [...document.querySelectorAll("#tiles .tile")];

// The pointer comes from the controller, below and in front of the dock.
const BASE = { x: 150, y: 980 };
function aimAt(x, y) {
  cursor.style.left = ripple.style.left = `${x}px`;
  cursor.style.top = ripple.style.top = `${y}px`;
  // Screen coordinates to world coordinates: the middle screen is 620 wide, centred on 0.
  const wx = x - 310, wy = y;
  const dx = BASE.x - wx, dy = BASE.y - wy;
  laser.style.left = `${wx}px`;
  laser.style.top = `${wy}px`;
  laser.style.height = `${Math.hypot(dx, dy)}px`;
  laser.style.transform = `translateZ(1px) rotate(${Math.atan2(-dx, dy)}rad)`;
}
// Where a tile's middle is, in the screen's own coordinates (transforms don't change layout).
function tileCentre(t) {
  let x = t.offsetWidth / 2, y = t.offsetHeight / 2;
  for (let el = t; el && el !== screen; el = el.offsetParent) { x += el.offsetLeft; y += el.offsetTop; }
  return { x, y };
}
aimAt(372, 176);

if (!reduced) {
  world.classList.add("intro");

  // Point at a few games, the way you'd browse a library with the controller.
  let pos = { x: 372, y: 176 };
  let running = false, loop = null;
  const glide = (to, ms) => new Promise((done) => {
    const from = { ...pos }, t0 = performance.now();
    const step = (now) => {
      const k = Math.min(1, (now - t0) / ms), e = k < .5 ? 2 * k * k : 1 - (-2 * k + 2) ** 2 / 2;
      pos = { x: from.x + (to.x - from.x) * e, y: from.y + (to.y - from.y) * e };
      aimAt(pos.x, pos.y);
      k < 1 ? requestAnimationFrame(step) : done();
    };
    requestAnimationFrame(step);
  });
  const browse = async () => {
    await wait(2400);
    const order = [5, 2, 7, 0, 6, 3];
    for (let i = 0; running; i = (i + 1) % order.length) {
      const t = tiles[order[i]];
      await glide(tileCentre(t), 900);
      if (!running) break;
      t.classList.add("hover");
      await wait(500);
      if (i % 2 === 0) {
        ripple.classList.remove("go");
        void ripple.offsetWidth;
        ripple.classList.add("go");
      }
      await wait(1100);
      t.classList.remove("hover");
    }
    loop = null;
  };
  whileVisible(document.getElementById("stage"), (on) => {
    running = on;
    if (on && !loop) loop = browse();
  }, 0.1);

  // Moving the mouse turns your head a little, as it would in the headset.
  if (matchMedia("(pointer: fine)").matches) {
    addEventListener("pointermove", (e) => {
      world.style.setProperty("--look-x", ((e.clientX / innerWidth - 0.5) * 2).toFixed(3));
      world.style.setProperty("--look-y", ((e.clientY / innerHeight - 0.5) * 2).toFixed(3));
    }, { passive: true });
  }
}

// ---- keyboard: typing goes to the window in focus on the PC ----
if (!reduced) {
  const kb = document.getElementById("keyboard");
  const typed = document.getElementById("typed");
  const keys = new Map([...kb.querySelectorAll("i")].map((k) => [k.dataset.key ?? k.textContent.toLowerCase(), k]));
  const lines = ["notes for thursday", "meet at the lab at ten", "send the build to sam"];
  let running = false, loop = null;
  const type = async () => {
    for (let n = 0; running; n = (n + 1) % lines.length) {
      kb.classList.add("typing");
      typed.textContent = "";
      for (const ch of lines[n]) {
        if (!running) break;
        const key = keys.get(ch);
        key?.classList.add("down");
        typed.textContent += ch;
        await wait(70);
        key?.classList.remove("down");
        await wait(60 + Math.random() * 90);
      }
      await wait(1800);
    }
    kb.classList.remove("typing");
    typed.textContent = "";
    loop = null;
  };
  whileVisible(kb, (on) => {
    running = on;
    if (on && !loop) loop = type();
  }, 0.5);
}

// ---- route: introduced first, then direct. Plays once, when it's on screen. ----
if (!reduced) {
  const route = document.getElementById("route");
  route.classList.add("armed");
  const io = new IntersectionObserver(([e]) => {
    if (e.isIntersecting) {
      route.classList.add("play");
      io.disconnect();
    }
  }, { threshold: 0.5 });
  io.observe(route);
}
