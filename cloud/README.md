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
- 密钥：`JWT_SECRET` 是 Worker secret，不进仓库；设备密钥只存 SHA-256 哈希，
  用户密码存 PBKDF2-HMAC-SHA256（10 万次迭代 + 随机盐）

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
| POST | `/api/auth/register` | `{email,password}` → `{token}`（密码 ≥8 位） |
| POST | `/api/auth/login` | `{email,password}` → `{token}` |
| GET | `/api/devices` | 我的设备列表（Bearer JWT）：id、name、online（3 分钟内上报过）、last_seen、summary |
| POST | `/api/devices/claim` | `{device_id,device_secret,name}` 认领设备；已被别人认领返回 409 |
| GET | `/api/devices/:id/state` | 最近一次完整状态 + online / last_seen |
| GET | `/api/devices/:id/history?days=30` | 每日电量行 `[{date,solar_wh,load_wh,adapter_wh,battery_wh}]`，App 自行聚合周/月/年 |
| POST | `/api/devices/:id/settings` | 阈值等设置（adapter_on_v 9–12、adapter_off_v 10–13、full_v 11–13、charge_min_v 8–11、dwell_min 1–120，另可带 device_name / mqtt_*），排队为 set_settings 指令，返回 command_id |
| POST | `/api/devices/:id/cmd` | `{cmd,pack}` 排队指令（clear_scrap 需 pack 1–5） |
| DELETE | `/api/devices/:id` | 解绑并删除该设备的指令与电量历史（仅所有者） |
| GET | `/api/health` | 健康检查 |
| GET | `/` | 简单中文落地页 |

错误统一返回 JSON `{"ok":false,"error":"..."}`。auth 接口有同 IP 限流
（10 分钟 30 次）。所有用户端接口都校验设备所有权。

## 部署

前置：Cloudflare 账号下已有 zone `250886.xyz`，D1 数据库
`battery-switch-db` 已创建、schema 已应用（`schema.sql`），
`wrangler.toml` 里填好 database_id。

```bash
cd cloud
npx wrangler@4 deploy                       # 部署 Worker + 绑定 bat.250886.xyz
openssl rand -hex 32 | npx wrangler@4 secret put JWT_SECRET   # 设置 JWT 密钥（只做一次）
```

在 Muse 环境里用 `python3 deploy.py` 代替第一条（凭证走连接器代理，
不落盘、不进日志）。换 JWT_SECRET 会使所有已登录 token 失效，用户需重新登录。

改 schema 后用 D1 控制台或 API 重新执行 `schema.sql`（全是 IF NOT EXISTS，可重复跑）。
