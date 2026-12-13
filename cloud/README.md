# 电池切换板云端后端（Cloudflare Worker + D1）

线上地址：**https://bat.250886.xyz**

让安卓 App 在局域网外也能查看板子状态、改设置。板子连上家里 WiFi 后
每 60 秒 HTTPS 上报一次完整状态、每 20 秒轮询一次待执行指令；
App 注册账号后认领设备（device_id + device_secret 经蓝牙从板子读出），
之后远程看状态、看电量历史、改阈值都走这里。本地蓝牙/局域网模式不依赖云端。

## 架构

- Worker：`battery-switch-cloud`（`src/index.js`，纯 JS 无构建步骤）
- D1：`battery-switch-db`（表：users / devices / commands / energy_daily / auth_attempts）
- 域名：`bat.250886.xyz` 作为 Worker 自定义域名（DNS 记录与证书由 Cloudflare 自动管理）
- 密钥：`JWT_SECRET` 与 SMTP 配置（`SMTP_HOST` / `SMTP_PORT` / `SMTP_USER` /
  `SMTP_PASS` / `SMTP_FROM`）都是 Worker secret，不进仓库；设备密钥只存
  SHA-256 哈希，用户密码与邮箱验证码存 PBKDF2-HMAC-SHA256（10 万次迭代 + 随机盐）
- 邮件：注册验证码与找回密码验证码经阿里云企业邮箱 SMTP（465 隐式 TLS，
  Worker 用 `cloudflare:sockets` 直连）发送

## API

### 设备端（请求头 `X-Device-Id` + `X-Device-Secret`）

| 方法 | 路径 | 说明 |
|---|---|---|
| POST | `/api/device/state` | 上报完整状态 JSON（同局域网 `/api/state` 结构，外加 `date` 当天日期）。存为 last_state，并按 `energy.day`（或扁平 `*_today_wh`）upsert 当日电量。未认领返回 403 `{"error":"unclaimed"}` |
| GET | `/api/device/commands` | 拉待执行指令 `{"commands":[{"id","cmd","payload"}]}`，cmd ∈ `set_settings` / `clear_scrap` / `clear_scrap_all` / `reboot` / `factory_reset` |
| POST | `/api/device/ack` | `{"ids":[...]}` 确认指令已执行 |

### 用户端

| 方法 | 路径 | 说明 |
|---|---|---|
| POST | `/api/auth/register` | `{email,password}`（密码 ≥8 位）→ `{ok,need_verify:true}`，发 6 位注册验证码到邮箱，不直接发 token；已验证邮箱返回 409 `email_taken`，临时邮箱域名返回 400 `disposable_email` |
| POST | `/api/auth/verify` | `{email,code}` 校验注册验证码（10 分钟有效、最多错 5 次）→ `{token}` |
| POST | `/api/auth/resend` | `{email}` 重发注册验证码（60 秒冷却、每小时最多 5 封）；邮箱不存在/已验证也返回 ok |
| POST | `/api/auth/forgot` | `{email}` 找回密码：只给已验证账号发重置验证码，无论邮箱是否存在都返回 `{ok:true}`，防枚举 |
| POST | `/api/auth/reset` | `{email,code,new_password}` 校验重置验证码后改密码 → `{token}`；同时递增 token_version，旧 token 全部失效 |
| POST | `/api/auth/login` | `{email,password}` → `{token}`；未验证邮箱返回 403 `email_not_verified` |
| GET | `/api/devices` | 我的设备列表（Bearer JWT）：id、name、online（3 分钟内上报过）、last_seen、summary |
| POST | `/api/devices/claim` | `{device_id,device_secret,name}` 认领设备；已被别人认领返回 409 |
| GET | `/api/devices/:id/state` | 最近一次完整状态 + online / last_seen |
| GET | `/api/devices/:id/history?days=30` | 每日电量行 `[{date,solar_wh,load_wh,adapter_wh,battery_wh}]`，App 自行聚合周/月/年 |
| POST | `/api/devices/:id/settings` | 阈值等设置（adapter_on_v 9–12、adapter_off_v 10–13、full_v 11–13、charge_min_v 8–11、dwell_min 1–120，另可带 device_name / mqtt_*），排队为 set_settings 指令，返回 command_id |
| POST | `/api/devices/:id/cmd` | `{cmd,pack}` 排队指令（clear_scrap 需 pack 1–5） |
| DELETE | `/api/devices/:id` | 解绑并删除该设备的指令与电量历史（仅所有者） |
| GET | `/api/health` | 健康检查 |
| GET | `/` | 简单中文落地页 |

错误统一返回 JSON `{"ok":false,"error":"..."}`。所有用户端接口都校验设备所有权。

### 防注册机

- 注册必须通过邮箱 6 位验证码，未验证账号不能登录、拿不到 token；
- 一次性/临时邮箱域名黑名单拦截；
- 验证码 10 分钟过期、PBKDF2 加盐哈希存储、错 5 次锁码；
  注册码与找回密码码分开存、分开校验，不能串用；
- 同一邮箱发码 60 秒冷却、每小时最多 5 封（注册与找回密码共用额度）；
- auth 接口同 IP 限流（10 分钟 30 次）；
- `/api/auth/forgot` 与 `/api/auth/resend` 对不存在的邮箱也返回 ok，防账号枚举
  （注册时已验证邮箱返回 409 是例外，为方便 App 提示用户直接登录而保留）。

## 部署

前置：Cloudflare 账号下已有 zone `250886.xyz`，D1 数据库
`battery-switch-db` 已创建、schema 已应用（`schema.sql`），
`wrangler.toml` 里填好 database_id。

```bash
cd cloud
npx wrangler@4 deploy                       # 部署 Worker + 绑定 bat.250886.xyz
openssl rand -hex 32 | npx wrangler@4 secret put JWT_SECRET   # 设置 JWT 密钥（只做一次）
# SMTP 验证码邮件（阿里云企业邮箱，值只进 Worker secret，不要写进仓库）
printf '%s' 'smtp.qiye.aliyun.com' | npx wrangler@4 secret put SMTP_HOST
printf '%s' '465'                  | npx wrangler@4 secret put SMTP_PORT
printf '%s' '发信邮箱地址'          | npx wrangler@4 secret put SMTP_USER
printf '%s' '发信邮箱地址'          | npx wrangler@4 secret put SMTP_FROM
npx wrangler@4 secret put SMTP_PASS   # 交互输入邮箱密码/安全码
```

在 Muse 环境里用 `python3 deploy.py` 代替第一条（凭证走连接器代理，
不落盘、不进日志）。换 JWT_SECRET 会使所有已登录 token 失效，用户需重新登录。

全新库执行 `schema.sql` 即可。已有库升级到邮箱验证码版本时，先对 D1 执行一次
`migrations/001_email_verification.sql`（给 users 加验证/验证码/token_version 列），
再部署新 Worker；迁移文件不要重复跑。
