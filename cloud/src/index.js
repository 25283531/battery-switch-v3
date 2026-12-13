// battery-switch cloud backend — Cloudflare Worker + D1
// 远程查看/控制多路电池切换板：板子 HTTPS 上报状态 + 轮询指令，
// 安卓 App 账号登录后认领设备、看状态/历史、改设置。
// 协议见 cloud/README.md。无构建步骤，纯 JS module worker。

const JSON_HEADERS = { "Content-Type": "application/json; charset=utf-8" };
const CORS_HEADERS = {
  "Access-Control-Allow-Origin": "*",
  "Access-Control-Allow-Methods": "GET, POST, DELETE, OPTIONS",
  "Access-Control-Allow-Headers": "Authorization, Content-Type, X-Device-Id, X-Device-Secret",
};
const ONLINE_WINDOW_S = 180; // last_seen 3 分钟内视为在线
const TOKEN_TTL_S = 30 * 24 * 3600;
const PBKDF2_ITERATIONS = 100000;
const DEVICE_COMMANDS = ["set_settings", "clear_scrap", "clear_scrap_all", "reboot", "factory_reset"];

function json(obj, status = 200) {
  return new Response(JSON.stringify(obj), { status, headers: { ...JSON_HEADERS, ...CORS_HEADERS } });
}
function err(message, status = 400) {
  return json({ ok: false, error: message }, status);
}
const nowS = () => Math.floor(Date.now() / 1000);

// 上海时区日期 YYYY-MM-DD（电量日界线与固件一致）
function shanghaiDate(offsetDays = 0) {
  const d = new Date(Date.now() + 8 * 3600 * 1000 + offsetDays * 86400 * 1000);
  return d.toISOString().slice(0, 10);
}

// ---------- 编码 / 加密 ----------
const enc = new TextEncoder();
function b64url(bytes) {
  let s = "";
  for (const b of new Uint8Array(bytes)) s += String.fromCharCode(b);
  return btoa(s).replace(/\+/g, "-").replace(/\//g, "_").replace(/=+$/, "");
}
function b64urlDecode(str) {
  str = str.replace(/-/g, "+").replace(/_/g, "/");
  while (str.length % 4) str += "=";
  const bin = atob(str);
  const out = new Uint8Array(bin.length);
  for (let i = 0; i < bin.length; i++) out[i] = bin.charCodeAt(i);
  return out;
}
function hex(bytes) {
  return [...new Uint8Array(bytes)].map((b) => b.toString(16).padStart(2, "0")).join("");
}
async function sha256Hex(text) {
  return hex(await crypto.subtle.digest("SHA-256", enc.encode(text)));
}
function timingSafeEqual(a, b) {
  if (a.length !== b.length) return false;
  let diff = 0;
  for (let i = 0; i < a.length; i++) diff |= a.charCodeAt(i) ^ b.charCodeAt(i);
  return diff === 0;
}
async function pbkdf2(password, saltHex) {
  const salt = Uint8Array.from(saltHex.match(/../g).map((h) => parseInt(h, 16)));
  const key = await crypto.subtle.importKey("raw", enc.encode(password), "PBKDF2", false, ["deriveBits"]);
  const bits = await crypto.subtle.deriveBits(
    { name: "PBKDF2", hash: "SHA-256", salt, iterations: PBKDF2_ITERATIONS }, key, 256);
  return hex(bits);
}
async function signJwt(env, user) {
  const header = b64url(enc.encode(JSON.stringify({ alg: "HS256", typ: "JWT" })));
  const payload = b64url(enc.encode(JSON.stringify({
    sub: user.id, email: user.email, iat: nowS(), exp: nowS() + TOKEN_TTL_S,
  })));
  const data = `${header}.${payload}`;
  const key = await crypto.subtle.importKey("raw", enc.encode(env.JWT_SECRET),
    { name: "HMAC", hash: "SHA-256" }, false, ["sign"]);
  const sig = await crypto.subtle.sign("HMAC", key, enc.encode(data));
  return `${data}.${b64url(sig)}`;
}
async function verifyJwt(env, token) {
  const parts = token.split(".");
  if (parts.length !== 3) return null;
  const key = await crypto.subtle.importKey("raw", enc.encode(env.JWT_SECRET),
    { name: "HMAC", hash: "SHA-256" }, false, ["verify"]);
  const ok = await crypto.subtle.verify("HMAC", key, b64urlDecode(parts[2]),
    enc.encode(`${parts[0]}.${parts[1]}`));
  if (!ok) return null;
  try {
    const payload = JSON.parse(new TextDecoder().decode(b64urlDecode(parts[1])));
    if (!payload.exp || payload.exp < nowS()) return null;
    return payload;
  } catch { return null; }
}

// ---------- 通用校验 ----------
async function readJson(request, maxBytes = 65536) {
  const text = await request.text();
  if (text.length > maxBytes) throw new Error("body_too_large");
  if (!text) return {};
  const obj = JSON.parse(text);
  if (typeof obj !== "object" || obj === null || Array.isArray(obj)) throw new Error("bad_json");
  return obj;
}
const isEmail = (s) => typeof s === "string" && /^[^\s@]+@[^\s@]+\.[^\s@]+$/.test(s) && s.length <= 254;
const num = (v) => (typeof v === "number" && Number.isFinite(v) ? v : null);

// auth 接口简单限流：同 IP 10 分钟内最多 30 次
async function rateLimitAuth(env, request) {
  const ip = request.headers.get("CF-Connecting-IP") || "unknown";
  const windowStart = Math.floor(nowS() / 600) * 600;
  await env.DB.prepare(
    `INSERT INTO auth_attempts (ip, window_start, count) VALUES (?1, ?2, 1)
     ON CONFLICT(ip, window_start) DO UPDATE SET count = count + 1`
  ).bind(ip, windowStart).run();
  const row = await env.DB.prepare(
    "SELECT count FROM auth_attempts WHERE ip = ?1 AND window_start = ?2"
  ).bind(ip, windowStart).first();
  return row && row.count > 30;
}

async function requireUser(env, request) {
  const auth = request.headers.get("Authorization") || "";
  if (!auth.startsWith("Bearer ")) return null;
  const payload = await verifyJwt(env, auth.slice(7).trim());
  if (!payload) return null;
  const user = await env.DB.prepare("SELECT id, email FROM users WHERE id = ?1")
    .bind(payload.sub).first();
  return user || null;
}

// 设备鉴权：X-Device-Id + X-Device-Secret（与认领时存的 SHA-256 比对）
async function requireDevice(env, request) {
  const id = request.headers.get("X-Device-Id");
  const secret = request.headers.get("X-Device-Secret");
  if (!id || !secret) return { error: err("missing_device_auth", 401) };
  const dev = await env.DB.prepare("SELECT id, secret_hash FROM devices WHERE id = ?1")
    .bind(id).first();
  if (!dev) return { error: err("unclaimed", 403) };
  const hash = await sha256Hex(secret);
  if (!timingSafeEqual(hash, dev.secret_hash)) return { error: err("bad_device_secret", 403) };
  return { device: dev };
}

async function ownedDevice(env, user, id) {
  return env.DB.prepare("SELECT * FROM devices WHERE id = ?1 AND owner_id = ?2")
    .bind(id, user.id).first();
}

// ---------- 设备端 ----------
async function deviceState(env, request) {
  const { device, error } = await requireDevice(env, request);
  if (error) return error;
  let body;
  try { body = await readJson(request); } catch { return err("bad_json"); }

  const ts = nowS();
  await env.DB.prepare("UPDATE devices SET last_state = ?1, last_seen = ?2 WHERE id = ?3")
    .bind(JSON.stringify(body), ts, device.id).run();

  // 每日电量 upsert：优先 energy.day，其次扁平 *_today_wh；日期优先 body.date
  const day = (body.energy && typeof body.energy === "object" && body.energy.day) || {};
  const solar = num(day.solar_wh) ?? num(body.solar_today_wh);
  const load = num(day.load_wh) ?? num(body.load_today_wh);
  const adapter = num(day.adapter_wh) ?? num(body.adapter_today_wh);
  const battery = num(day.battery_wh) ?? num(body.battery_today_wh);
  if (solar !== null || load !== null) {
    const date = /^\d{4}-\d{2}-\d{2}$/.test(body.date || "") ? body.date : shanghaiDate();
    await env.DB.prepare(
      `INSERT INTO energy_daily (device_id, date, solar_wh, load_wh, adapter_wh, battery_wh)
       VALUES (?1, ?2, ?3, ?4, ?5, ?6)
       ON CONFLICT(device_id, date) DO UPDATE SET
         solar_wh = excluded.solar_wh, load_wh = excluded.load_wh,
         adapter_wh = excluded.adapter_wh, battery_wh = excluded.battery_wh`
    ).bind(device.id, date,
      Math.max(0, solar ?? 0), Math.max(0, load ?? 0),
      Math.max(0, adapter ?? 0), Math.max(0, battery ?? 0)).run();
  }
  return json({ ok: true, server_time: ts });
}

async function deviceCommands(env, request) {
  const { device, error } = await requireDevice(env, request);
  if (error) return error;
  const { results } = await env.DB.prepare(
    `SELECT id, cmd, payload FROM commands
     WHERE device_id = ?1 AND status = 'pending' ORDER BY id ASC LIMIT 20`
  ).bind(device.id).all();
  return json({
    ok: true,
    commands: results.map((r) => ({
      id: r.id, cmd: r.cmd,
      payload: r.payload ? JSON.parse(r.payload) : {},
    })),
  });
}

async function deviceAck(env, request) {
  const { device, error } = await requireDevice(env, request);
  if (error) return error;
  let body;
  try { body = await readJson(request); } catch { return err("bad_json"); }
  const ids = Array.isArray(body.ids)
    ? body.ids.filter((x) => Number.isInteger(x)).slice(0, 50) : [];
  for (const id of ids) {
    await env.DB.prepare(
      `UPDATE commands SET status = 'done', acked_at = ?1
       WHERE id = ?2 AND device_id = ?3 AND status = 'pending'`
    ).bind(nowS(), id, device.id).run();
  }
  return json({ ok: true, acked: ids.length });
}

// ---------- 用户端 ----------
async function authRegister(env, request) {
  if (await rateLimitAuth(env, request)) return err("rate_limited", 429);
  let body;
  try { body = await readJson(request); } catch { return err("bad_json"); }
  const email = typeof body.email === "string" ? body.email.trim().toLowerCase() : "";
  const password = typeof body.password === "string" ? body.password : "";
  if (!isEmail(email)) return err("bad_email");
  if (password.length < 8 || password.length > 128) return err("password_too_short");
  const exists = await env.DB.prepare("SELECT id FROM users WHERE email = ?1").bind(email).first();
  if (exists) return err("email_taken", 409);
  const salt = hex(crypto.getRandomValues(new Uint8Array(16)));
  const hash = await pbkdf2(password, salt);
  const res = await env.DB.prepare(
    "INSERT INTO users (email, pass_hash, salt, created_at) VALUES (?1, ?2, ?3, ?4)"
  ).bind(email, hash, salt, nowS()).run();
  const user = { id: res.meta.last_row_id, email };
  return json({ ok: true, token: await signJwt(env, user), user });
}

async function authLogin(env, request) {
  if (await rateLimitAuth(env, request)) return err("rate_limited", 429);
  let body;
  try { body = await readJson(request); } catch { return err("bad_json"); }
  const email = typeof body.email === "string" ? body.email.trim().toLowerCase() : "";
  const password = typeof body.password === "string" ? body.password : "";
  const user = await env.DB.prepare("SELECT * FROM users WHERE email = ?1").bind(email).first();
  if (!user) return err("bad_credentials", 401);
  const hash = await pbkdf2(password, user.salt);
  if (!timingSafeEqual(hash, user.pass_hash)) return err("bad_credentials", 401);
  return json({
    ok: true,
    token: await signJwt(env, user),
    user: { id: user.id, email: user.email },
  });
}

function summarize(stateJson) {
  if (!stateJson) return null;
  try {
    const s = JSON.parse(stateJson);
    const bat = Array.isArray(s.bat) ? s.bat
      : [s.bat1_v, s.bat2_v, s.bat3_v, s.bat4_v, s.bat5_v].filter((v) => num(v) !== null);
    return {
      mode: s.mode ?? null,
      bat,
      adapter_on: !!s.adapter_on,
      charging: s.charging ?? s.charging_pack ?? 0,
      highest: s.highest ?? s.highest_pack ?? 0,
      solar_today_wh: num(s.solar_today_wh) ?? num(s.energy?.day?.solar_wh),
      load_today_wh: num(s.load_today_wh) ?? num(s.energy?.day?.load_wh),
      scrap_count: Array.isArray(s.scrap) ? s.scrap.filter(Boolean).length : 0,
      fw: s.fw ?? null,
    };
  } catch { return null; }
}

async function listDevices(env, user) {
  const { results } = await env.DB.prepare(
    "SELECT id, name, last_state, last_seen, created_at FROM devices WHERE owner_id = ?1 ORDER BY created_at ASC"
  ).bind(user.id).all();
  const ts = nowS();
  return json({
    ok: true,
    devices: results.map((d) => ({
      id: d.id, name: d.name,
      online: !!d.last_seen && ts - d.last_seen < ONLINE_WINDOW_S,
      last_seen: d.last_seen,
      summary: summarize(d.last_state),
    })),
  });
}

async function claimDevice(env, user, request) {
  let body;
  try { body = await readJson(request); } catch { return err("bad_json"); }
  const deviceId = typeof body.device_id === "string" ? body.device_id.trim() : "";
  const secret = typeof body.device_secret === "string" ? body.device_secret : "";
  const name = typeof body.name === "string" && body.name.trim()
    ? body.name.trim().slice(0, 64) : "电池切换板";
  if (!deviceId || deviceId.length > 128) return err("bad_device_id");
  if (!secret || secret.length > 256) return err("bad_device_secret");
  const hash = await sha256Hex(secret);
  const existing = await env.DB.prepare("SELECT * FROM devices WHERE id = ?1").bind(deviceId).first();
  if (existing) {
    if (existing.owner_id !== user.id) return err("already_claimed", 409);
    if (!timingSafeEqual(hash, existing.secret_hash)) return err("bad_device_secret", 403);
    await env.DB.prepare("UPDATE devices SET name = ?1 WHERE id = ?2").bind(name, deviceId).run();
    return json({ ok: true, device: { id: deviceId, name } });
  }
  await env.DB.prepare(
    `INSERT INTO devices (id, owner_id, name, secret_hash, last_state, last_seen, created_at)
     VALUES (?1, ?2, ?3, ?4, NULL, NULL, ?5)`
  ).bind(deviceId, user.id, name, hash, nowS()).run();
  return json({ ok: true, device: { id: deviceId, name } });
}

async function deviceDetailState(env, user, id) {
  const dev = await ownedDevice(env, user, id);
  if (!dev) return err("device_not_found", 404);
  let state = null;
  try { state = dev.last_state ? JSON.parse(dev.last_state) : null; } catch { /* ignore */ }
  return json({
    ok: true, id: dev.id, name: dev.name,
    online: !!dev.last_seen && nowS() - dev.last_seen < ONLINE_WINDOW_S,
    last_seen: dev.last_seen, state,
  });
}

async function deviceHistory(env, user, id, url) {
  const dev = await ownedDevice(env, user, id);
  if (!dev) return err("device_not_found", 404);
  let days = parseInt(url.searchParams.get("days") || "30", 10);
  if (!Number.isFinite(days)) days = 30;
  days = Math.min(366, Math.max(1, days));
  const since = shanghaiDate(-(days - 1));
  const { results } = await env.DB.prepare(
    `SELECT date, solar_wh, load_wh, adapter_wh, battery_wh FROM energy_daily
     WHERE device_id = ?1 AND date >= ?2 ORDER BY date ASC`
  ).bind(id, since).all();
  return json({ ok: true, days: results });
}

const SETTING_RANGES = {
  adapter_on_v: [9.0, 12.0], adapter_off_v: [10.0, 13.0],
  full_v: [11.0, 13.0], charge_min_v: [8.0, 11.0], dwell_min: [1, 120],
};
async function queueCommand(env, deviceId, cmd, payload) {
  const res = await env.DB.prepare(
    `INSERT INTO commands (device_id, cmd, payload, status, created_at)
     VALUES (?1, ?2, ?3, 'pending', ?4)`
  ).bind(deviceId, cmd, JSON.stringify(payload ?? {}), nowS()).run();
  return res.meta.last_row_id;
}

async function deviceSettings(env, user, id, request) {
  const dev = await ownedDevice(env, user, id);
  if (!dev) return err("device_not_found", 404);
  let body;
  try { body = await readJson(request); } catch { return err("bad_json"); }
  const payload = {};
  for (const [field, [lo, hi]] of Object.entries(SETTING_RANGES)) {
    if (body[field] === undefined) continue;
    const v = num(body[field]);
    if (v === null || v < lo || v > hi) return err(`bad_${field}`);
    payload[field] = field === "dwell_min" ? Math.round(v) : v;
  }
  if (payload.adapter_on_v !== undefined && payload.adapter_off_v !== undefined
      && payload.adapter_off_v <= payload.adapter_on_v) return err("adapter_off_must_exceed_on");
  if (typeof body.device_name === "string" && body.device_name.trim())
    payload.device_name = body.device_name.trim().slice(0, 64);
  if (typeof body.mqtt_host === "string") payload.mqtt_host = body.mqtt_host.slice(0, 128);
  if (body.mqtt_port !== undefined) {
    const p = num(body.mqtt_port);
    if (p === null || p < 1 || p > 65535) return err("bad_mqtt_port");
    payload.mqtt_port = Math.round(p);
  }
  if (typeof body.mqtt_user === "string") payload.mqtt_user = body.mqtt_user.slice(0, 128);
  if (typeof body.mqtt_pass === "string" && body.mqtt_pass) payload.mqtt_pass = body.mqtt_pass.slice(0, 128);
  if (typeof body.mqtt_enabled === "boolean") payload.mqtt_enabled = body.mqtt_enabled;
  if (Object.keys(payload).length === 0) return err("empty_settings");
  const commandId = await queueCommand(env, id, "set_settings", payload);
  return json({ ok: true, command_id: commandId });
}

async function deviceCmd(env, user, id, request) {
  const dev = await ownedDevice(env, user, id);
  if (!dev) return err("device_not_found", 404);
  let body;
  try { body = await readJson(request); } catch { return err("bad_json"); }
  const cmd = typeof body.cmd === "string" ? body.cmd : "";
  if (!DEVICE_COMMANDS.includes(cmd) || cmd === "set_settings") return err("bad_cmd");
  const payload = {};
  if (cmd === "clear_scrap") {
    const pack = num(body.pack);
    if (pack === null || pack < 1 || pack > 5) return err("bad_pack");
    payload.pack = Math.round(pack);
  }
  const commandId = await queueCommand(env, id, cmd, payload);
  return json({ ok: true, command_id: commandId });
}

async function deleteDevice(env, user, id) {
  const dev = await ownedDevice(env, user, id);
  if (!dev) return err("device_not_found", 404);
  await env.DB.batch([
    env.DB.prepare("DELETE FROM commands WHERE device_id = ?1").bind(id),
    env.DB.prepare("DELETE FROM energy_daily WHERE device_id = ?1").bind(id),
    env.DB.prepare("DELETE FROM devices WHERE id = ?1").bind(id),
  ]);
  return json({ ok: true });
}

// ---------- 首页 ----------
const LANDING = `<!DOCTYPE html>
<html lang="zh-CN"><head><meta charset="utf-8">
<meta name="viewport" content="width=device-width, initial-scale=1">
<title>电池切换板云端</title>
<style>body{font-family:system-ui,sans-serif;max-width:640px;margin:40px auto;padding:0 20px;line-height:1.7;color:#222}
h1{font-size:24px}.ok{color:#1a7f37}</style></head><body>
<h1>多路电池切换板 · 云端服务</h1>
<p>这是电池切换板（5 路电池 + 适配器）的云端后端，配合安卓 App 使用：
手机不在家里的局域网内，也能查看电池电压、发电/用电量、供电比例，
并远程修改设置。</p>
<p>使用方法：安装安卓 App，蓝牙配网添加设备后，在 App 里注册账号并绑定设备即可。</p>
<p>服务状态：<span class="ok">运行中</span>（API 健康检查见 <a href="/api/health">/api/health</a>）</p>
</body></html>`;

// ---------- 路由 ----------
export default {
  async fetch(request, env) {
    const url = new URL(request.url);
    const path = url.pathname.replace(/\/+$/, "") || "/";
    const method = request.method;

    if (method === "OPTIONS") return new Response(null, { status: 204, headers: CORS_HEADERS });
    if (path === "/" && method === "GET")
      return new Response(LANDING, { headers: { "Content-Type": "text/html; charset=utf-8" } });
    if (path === "/api/health" && method === "GET")
      return json({ ok: true, service: "battery-switch-cloud", time: nowS() });

    try {
      // 设备端（X-Device-Id / X-Device-Secret）
      if (path === "/api/device/state" && method === "POST") return await deviceState(env, request);
      if (path === "/api/device/commands" && method === "GET") return await deviceCommands(env, request);
      if (path === "/api/device/ack" && method === "POST") return await deviceAck(env, request);

      // 账号
      if (path === "/api/auth/register" && method === "POST") return await authRegister(env, request);
      if (path === "/api/auth/login" && method === "POST") return await authLogin(env, request);

      // 用户端（Bearer JWT）
      if (path.startsWith("/api/devices")) {
        const user = await requireUser(env, request);
        if (!user) return err("unauthorized", 401);
        if (path === "/api/devices" && method === "GET") return await listDevices(env, user);
        if (path === "/api/devices/claim" && method === "POST") return await claimDevice(env, user, request);
        const m = path.match(/^\/api\/devices\/([^/]+)(\/(state|history|settings|cmd))?$/);
        if (m) {
          const id = decodeURIComponent(m[1]);
          const sub = m[3];
          if (!sub && method === "DELETE") return await deleteDevice(env, user, id);
          if (sub === "state" && method === "GET") return await deviceDetailState(env, user, id);
          if (sub === "history" && method === "GET") return await deviceHistory(env, user, id, url);
          if (sub === "settings" && method === "POST") return await deviceSettings(env, user, id, request);
          if (sub === "cmd" && method === "POST") return await deviceCmd(env, user, id, request);
        }
        return err("not_found", 404);
      }

      return err("not_found", 404);
    } catch (e) {
      console.error("unhandled", e && e.message);
      return err("internal_error", 500);
    }
  },
};
