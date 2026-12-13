// battery-switch cloud backend — Cloudflare Worker + D1
// 远程查看/控制多路电池切换板：板子 HTTPS 上报状态 + 轮询指令，
// 安卓 App 账号登录后认领设备、看状态/历史、改设置。
// 协议见 cloud/README.md。无构建步骤，纯 JS module worker。

import { connect } from "cloudflare:sockets";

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
const CODE_TTL_S = 10 * 60;          // 邮箱验证码有效期 10 分钟
const CODE_MAX_ATTEMPTS = 5;         // 单个验证码最多试错 5 次
const CODE_RESEND_COOLDOWN_S = 60;   // 同一邮箱两次发码至少间隔 60 秒
const CODE_MAX_SENDS_PER_HOUR = 5;   // 同一邮箱每小时最多发 5 封验证码邮件
// 一次性/临时邮箱域名黑名单（防注册机批量注册）
const DISPOSABLE_EMAIL_DOMAINS = new Set([
  "10minutemail.com", "bccto.me", "dispostable.com", "emailondeck.com",
  "fakeinbox.com", "getnada.com", "guerrillamail.com", "guerrillamailblock.com",
  "maildrop.cc", "mailinator.com", "mintemail.com", "mohmal.com",
  "pokemail.net", "sharklasers.com", "spam4.me", "temp-mail.org",
  "tempinbox.com", "tempmail.com", "throwawaymail.com", "trashmail.com",
  "yopmail.com",
]);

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
function b64Bytes(bytes) {
  let s = "";
  const arr = new Uint8Array(bytes);
  for (let i = 0; i < arr.length; i += 0x8000)
    s += String.fromCharCode(...arr.subarray(i, i + 0x8000));
  return btoa(s);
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
    sub: user.id, email: user.email, tv: user.token_version || 0,
    iat: nowS(), exp: nowS() + TOKEN_TTL_S,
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
const isEmail = (s) => {
  if (typeof s !== "string" || s.length > 254) return false;
  const parts = s.split("@");
  if (parts.length !== 2) return false;
  const [local, domain] = parts;
  if (!local || local.length > 64 || local.startsWith(".") || local.endsWith(".")
      || local.includes("..") || !/^[A-Za-z0-9.!#$%&'*+/=?^_`{|}~-]+$/.test(local)) return false;
  const labels = domain.split(".");
  if (labels.length < 2) return false;
  if (!/^[A-Za-z]{2,}$/.test(labels[labels.length - 1])) return false;
  return labels.every((label) => /^[A-Za-z0-9](?:[A-Za-z0-9-]{0,61}[A-Za-z0-9])?$/.test(label));
};
const isDisposableEmail = (email) => {
  const domain = email.split("@")[1] || "";
  for (const blocked of DISPOSABLE_EMAIL_DOMAINS)
    if (domain === blocked || domain.endsWith(`.${blocked}`)) return true;
  return false;
};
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

// ---------- SMTP 发信（阿里云企业邮箱，465 隐式 TLS） ----------
// 配置只从 Worker secrets 读：SMTP_HOST / SMTP_PORT / SMTP_USER / SMTP_PASS / SMTP_FROM。
async function smtpSend(env, { to, subject, text }) {
  const host = env.SMTP_HOST;
  const port = parseInt(env.SMTP_PORT || "465", 10);
  const user = env.SMTP_USER;
  const pass = env.SMTP_PASS;
  const from = env.SMTP_FROM || user;
  if (!host || !user || !pass || !from || !Number.isFinite(port))
    throw new Error("smtp_not_configured");
  if (/[\r\n]/.test(to) || /[\r\n]/.test(from)) throw new Error("smtp_bad_address");

  const socket = connect(
    { hostname: host, port },
    { secureTransport: "on", allowHalfOpen: false },
  );
  const writer = socket.writable.getWriter();
  const reader = socket.readable.getReader();
  const decoder = new TextDecoder();
  let buffer = "";

  async function readReply(stage) {
    const deadline = Date.now() + 15000;
    for (;;) {
      const lines = buffer.split("\r\n");
      // buffer 末尾若不是完整行，最后一截留在 buffer 里
      buffer = lines.pop() ?? "";
      for (const line of lines) {
        const m = line.match(/^(\d{3})([ -])(.*)$/);
        if (!m) continue;
        if (m[2] === "-") continue; // 多行回复的中间行
        return { code: parseInt(m[1], 10), text: m[3] };
      }
      const remaining = deadline - Date.now();
      if (remaining <= 0) throw new Error(`smtp_timeout_${stage}`);
      const chunk = await Promise.race([
        reader.read(),
        new Promise((_, reject) =>
          setTimeout(() => reject(new Error(`smtp_timeout_${stage}`)), remaining)),
      ]);
      if (chunk.done) throw new Error(`smtp_closed_${stage}`);
      buffer += decoder.decode(chunk.value, { stream: true });
    }
  }
  async function command(line, stage, expected) {
    await writer.write(enc.encode(`${line}\r\n`));
    const reply = await readReply(stage);
    if (!expected.includes(reply.code)) throw new Error(`smtp_${stage}_${reply.code}`);
    return reply;
  }

  try {
    const greeting = await readReply("greeting");
    if (greeting.code !== 220) throw new Error(`smtp_greeting_${greeting.code}`);
    await command("EHLO bat.250886.xyz", "ehlo", [250]);
    await command("AUTH LOGIN", "auth", [334]);
    await command(b64Bytes(enc.encode(user)), "auth_user", [334]);
    await command(b64Bytes(enc.encode(pass)), "auth_pass", [235]);
    await command(`MAIL FROM:<${from}>`, "mail_from", [250]);
    await command(`RCPT TO:<${to}>`, "rcpt_to", [250, 251]);
    await command("DATA", "data", [354]);
    const fromDomain = from.split("@")[1] || "250886.xyz";
    const displayName = b64Bytes(enc.encode("电池切换板云端"));
    const subjectB64 = b64Bytes(enc.encode(subject));
    const bodyB64 = b64Bytes(enc.encode(text)).replace(/(.{76})/g, "$1\r\n");
    const message = [
      `From: =?UTF-8?B?${displayName}?= <${from}>`,
      `To: <${to}>`,
      `Subject: =?UTF-8?B?${subjectB64}?=`,
      `Date: ${new Date().toUTCString()}`,
      `Message-ID: <${crypto.randomUUID()}@${fromDomain}>`,
      "MIME-Version: 1.0",
      "Content-Type: text/plain; charset=utf-8",
      "Content-Transfer-Encoding: base64",
      "",
      bodyB64,
      ".",
      "",
    ].join("\r\n");
    await writer.write(enc.encode(message));
    const accepted = await readReply("message");
    if (accepted.code !== 250) throw new Error(`smtp_message_${accepted.code}`);
    try { await command("QUIT", "quit", [221]); } catch { /* 已投递，忽略 */ }
  } finally {
    try { await writer.close(); } catch { /* ignore */ }
    try { reader.releaseLock(); } catch { /* ignore */ }
    try { await socket.close(); } catch { /* ignore */ }
  }
}

function randomCode() {
  // 拒绝采样，避免取模偏差
  const limit = Math.floor(0x100000000 / 1000000) * 1000000;
  const buf = new Uint32Array(1);
  do { crypto.getRandomValues(buf); } while (buf[0] >= limit);
  return String(buf[0] % 1000000).padStart(6, "0");
}

// 发码限流：同邮箱 60 秒冷却、每小时最多 5 封（注册与找回密码共用额度）
function codeSendLimit(user, ts) {
  if (user && user.code_sent_at && ts - user.code_sent_at < CODE_RESEND_COOLDOWN_S)
    return { limited: true, retryAfter: CODE_RESEND_COOLDOWN_S - (ts - user.code_sent_at) };
  if (user && user.code_send_window_start
      && ts - user.code_send_window_start < 3600
      && (user.code_send_count || 0) >= CODE_MAX_SENDS_PER_HOUR)
    return { limited: true, retryAfter: 3600 - (ts - user.code_send_window_start) };
  return { limited: false };
}

async function sendCodeEmail(env, email, purpose, code) {
  const isReset = purpose === "reset";
  const subject = isReset ? "电池切换板找回密码验证码" : "电池切换板注册验证码";
  const action = isReset ? "找回电池切换板云端账号密码" : "注册电池切换板云端账号";
  const text = [
    `您正在${action}。`,
    "",
    `验证码：${code}`,
    "",
    `验证码 ${CODE_TTL_S / 60} 分钟内有效，请勿泄露给他人。`,
    isReset
      ? "如非本人操作，请忽略本邮件，并建议检查账号安全。"
      : "如非本人操作，请忽略本邮件。",
    "",
  ].join("\n");
  await smtpSend(env, { to: email, subject, text });
}

// 给已存在的用户行发验证码。purpose: "verify"（注册）| "reset"（找回密码），
// 两类码存不同列、不能串用。返回 {sent} / {limited, retryAfter} / {failed:true}
async function issueCode(env, user, purpose) {
  const ts = nowS();
  const limit = codeSendLimit(user, ts);
  if (limit.limited) return limit;
  const code = randomCode();
  const salt = hex(crypto.getRandomValues(new Uint8Array(16)));
  const hash = await pbkdf2(code, salt);
  const expires = ts + CODE_TTL_S;
  if (purpose === "reset") {
    await env.DB.prepare(
      `UPDATE users SET reset_code_hash = ?1, reset_code_salt = ?2,
         reset_expires_at = ?3, reset_attempts = 0 WHERE id = ?4`
    ).bind(hash, salt, expires, user.id).run();
  } else {
    await env.DB.prepare(
      `UPDATE users SET verify_code_hash = ?1, verify_code_salt = ?2,
         verify_expires_at = ?3, verify_attempts = 0 WHERE id = ?4`
    ).bind(hash, salt, expires, user.id).run();
  }
  try {
    await sendCodeEmail(env, user.email, purpose, code);
  } catch (e) {
    console.error("send code email failed", e && e.message);
    return { failed: true };
  }
  const inWindow = user.code_send_window_start
    && ts - user.code_send_window_start < 3600;
  await env.DB.prepare(
    `UPDATE users SET code_sent_at = ?1, code_send_window_start = ?2,
       code_send_count = ?3 WHERE id = ?4`
  ).bind(ts, inWindow ? user.code_send_window_start : ts,
    inWindow ? (user.code_send_count || 0) + 1 : 1, user.id).run();
  return { sent: true };
}

// 校验验证码。返回 {ok:true} 或 {error, status}；错码计次，满 5 次锁码。
async function checkCode(env, user, purpose, code) {
  const prefix = purpose === "reset" ? "reset" : "verify";
  const hash = user[`${prefix}_code_hash`];
  const salt = user[`${prefix}_code_salt`];
  const expires = user[`${prefix}_expires_at`];
  const attempts = user[`${prefix}_attempts`] || 0;
  if (!hash || !salt) return { error: "invalid_code", status: 400 };
  if (attempts >= CODE_MAX_ATTEMPTS) return { error: "too_many_attempts", status: 429 };
  if (!expires || expires < nowS()) return { error: "code_expired", status: 400 };
  if (typeof code !== "string" || !/^\d{6}$/.test(code))
    return { error: "invalid_code", status: 400 };
  const candidate = await pbkdf2(code, salt);
  if (!timingSafeEqual(candidate, hash)) {
    await env.DB.prepare(
      `UPDATE users SET ${prefix}_attempts = ${prefix}_attempts + 1 WHERE id = ?1`
    ).bind(user.id).run();
    if (attempts + 1 >= CODE_MAX_ATTEMPTS)
      return { error: "too_many_attempts", status: 429 };
    return { error: "invalid_code", status: 400 };
  }
  return { ok: true };
}

async function getUserByEmail(env, email) {
  return env.DB.prepare("SELECT * FROM users WHERE email = ?1").bind(email).first();
}

async function requireUser(env, request) {
  const auth = request.headers.get("Authorization") || "";
  if (!auth.startsWith("Bearer ")) return null;
  const payload = await verifyJwt(env, auth.slice(7).trim());
  if (!payload) return null;
  const user = await env.DB.prepare(
    "SELECT id, email, email_verified, token_version FROM users WHERE id = ?1"
  ).bind(payload.sub).first();
  if (!user || !user.email_verified) return null;
  // 找回密码重置后 token_version 递增，旧 token 全部失效
  if ((payload.tv || 0) !== (user.token_version || 0)) return null;
  return user;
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
// 注册：建未验证账号并发邮箱验证码，验证通过前不发 token、不能登录。
// 已验证邮箱重复注册返回 409；未验证的同邮箱重新注册会覆盖密码并重发码
// （发码限流照常生效，防止拿别人的邮箱刷邮件）。
async function authRegister(env, request) {
  if (await rateLimitAuth(env, request)) return err("rate_limited", 429);
  let body;
  try { body = await readJson(request); } catch { return err("bad_json"); }
  const email = typeof body.email === "string" ? body.email.trim().toLowerCase() : "";
  const password = typeof body.password === "string" ? body.password : "";
  if (!isEmail(email)) return err("bad_email");
  if (isDisposableEmail(email)) return err("disposable_email");
  if (password.length < 8 || password.length > 128) return err("password_too_short");
  let user = await getUserByEmail(env, email);
  if (user && user.email_verified) return err("email_taken", 409);
  if (user) {
    const limit = codeSendLimit(user, nowS());
    if (limit.limited)
      return json({ ok: false, error: "resend_cooldown", retry_after: limit.retryAfter }, 429);
  }
  const salt = hex(crypto.getRandomValues(new Uint8Array(16)));
  const hash = await pbkdf2(password, salt);
  if (user) {
    await env.DB.prepare(
      "UPDATE users SET pass_hash = ?1, salt = ?2 WHERE id = ?3"
    ).bind(hash, salt, user.id).run();
    user = { ...user, pass_hash: hash, salt };
  } else {
    const res = await env.DB.prepare(
      `INSERT INTO users (email, pass_hash, salt, created_at, email_verified, token_version)
       VALUES (?1, ?2, ?3, ?4, 0, 0)`
    ).bind(email, hash, salt, nowS()).run();
    user = {
      id: res.meta.last_row_id, email,
      code_sent_at: null, code_send_count: 0, code_send_window_start: null,
    };
  }
  const issued = await issueCode(env, user, "verify");
  if (issued.limited)
    return json({ ok: false, error: "resend_cooldown", retry_after: issued.retryAfter }, 429);
  if (issued.failed) return err("email_send_failed", 502);
  return json({ ok: true, need_verify: true, email, expires_in: CODE_TTL_S });
}

async function authVerify(env, request) {
  if (await rateLimitAuth(env, request)) return err("rate_limited", 429);
  let body;
  try { body = await readJson(request); } catch { return err("bad_json"); }
  const email = typeof body.email === "string" ? body.email.trim().toLowerCase() : "";
  const user = isEmail(email) ? await getUserByEmail(env, email) : null;
  if (!user || user.email_verified) return err("invalid_code");
  const checked = await checkCode(env, user, "verify", body.code);
  if (!checked.ok) return err(checked.error, checked.status);
  await env.DB.prepare(
    `UPDATE users SET email_verified = 1, verify_code_hash = NULL,
       verify_code_salt = NULL, verify_expires_at = NULL, verify_attempts = 0
     WHERE id = ?1`
  ).bind(user.id).run();
  return json({
    ok: true,
    token: await signJwt(env, user),
    user: { id: user.id, email: user.email },
  });
}

// 重发注册验证码。不存在/已验证的邮箱也返回 ok，不泄露账号是否存在。
async function authResend(env, request) {
  if (await rateLimitAuth(env, request)) return err("rate_limited", 429);
  let body;
  try { body = await readJson(request); } catch { return err("bad_json"); }
  const email = typeof body.email === "string" ? body.email.trim().toLowerCase() : "";
  const user = isEmail(email) ? await getUserByEmail(env, email) : null;
  if (!user || user.email_verified)
    return json({ ok: true, need_verify: true, expires_in: CODE_TTL_S });
  const issued = await issueCode(env, user, "verify");
  if (issued.limited)
    return json({ ok: false, error: "resend_cooldown", retry_after: issued.retryAfter }, 429);
  if (issued.failed) return err("email_send_failed", 502);
  return json({ ok: true, need_verify: true, expires_in: CODE_TTL_S });
}

// 找回密码：无论邮箱是否存在/是否已验证都返回 ok，只给已验证账号发码，
// 防止用这个接口枚举注册邮箱。限流触发时也静默返回 ok（旧码仍有效）。
async function authForgot(env, request) {
  if (await rateLimitAuth(env, request)) return err("rate_limited", 429);
  let body;
  try { body = await readJson(request); } catch { return err("bad_json"); }
  const email = typeof body.email === "string" ? body.email.trim().toLowerCase() : "";
  const user = isEmail(email) && !isDisposableEmail(email)
    ? await getUserByEmail(env, email) : null;
  if (user && user.email_verified) {
    const issued = await issueCode(env, user, "reset");
    if (issued.failed) console.error("forgot code email failed for user", user.id);
  }
  return json({ ok: true });
}

async function authReset(env, request) {
  if (await rateLimitAuth(env, request)) return err("rate_limited", 429);
  let body;
  try { body = await readJson(request); } catch { return err("bad_json"); }
  const email = typeof body.email === "string" ? body.email.trim().toLowerCase() : "";
  const newPassword = typeof body.new_password === "string" ? body.new_password : "";
  if (newPassword.length < 8 || newPassword.length > 128)
    return err("password_too_short");
  const user = isEmail(email) ? await getUserByEmail(env, email) : null;
  if (!user || !user.email_verified) return err("invalid_code");
  const checked = await checkCode(env, user, "reset", body.code);
  if (!checked.ok) return err(checked.error, checked.status);
  const salt = hex(crypto.getRandomValues(new Uint8Array(16)));
  const hash = await pbkdf2(newPassword, salt);
  const tokenVersion = (user.token_version || 0) + 1;
  await env.DB.prepare(
    `UPDATE users SET pass_hash = ?1, salt = ?2, token_version = ?3,
       reset_code_hash = NULL, reset_code_salt = NULL,
       reset_expires_at = NULL, reset_attempts = 0
     WHERE id = ?4`
  ).bind(hash, salt, tokenVersion, user.id).run();
  const fresh = { ...user, token_version: tokenVersion };
  return json({
    ok: true,
    token: await signJwt(env, fresh),
    user: { id: user.id, email: user.email },
  });
}

async function authLogin(env, request) {
  if (await rateLimitAuth(env, request)) return err("rate_limited", 429);
  let body;
  try { body = await readJson(request); } catch { return err("bad_json"); }
  const email = typeof body.email === "string" ? body.email.trim().toLowerCase() : "";
  const password = typeof body.password === "string" ? body.password : "";
  const user = await getUserByEmail(env, email);
  if (!user) return err("bad_credentials", 401);
  const hash = await pbkdf2(password, user.salt);
  if (!timingSafeEqual(hash, user.pass_hash)) return err("bad_credentials", 401);
  if (!user.email_verified) return err("email_not_verified", 403);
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
      if (path === "/api/auth/verify" && method === "POST") return await authVerify(env, request);
      if (path === "/api/auth/resend" && method === "POST") return await authResend(env, request);
      if (path === "/api/auth/forgot" && method === "POST") return await authForgot(env, request);
      if (path === "/api/auth/reset" && method === "POST") return await authReset(env, request);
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
