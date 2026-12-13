-- battery-switch cloud D1 schema
CREATE TABLE IF NOT EXISTS users (
  id INTEGER PRIMARY KEY AUTOINCREMENT,
  email TEXT NOT NULL UNIQUE,
  pass_hash TEXT NOT NULL,
  salt TEXT NOT NULL,
  created_at INTEGER NOT NULL,
  email_verified INTEGER NOT NULL DEFAULT 0,
  token_version INTEGER NOT NULL DEFAULT 0,
  verify_code_hash TEXT,
  verify_code_salt TEXT,
  verify_expires_at INTEGER,
  verify_attempts INTEGER NOT NULL DEFAULT 0,
  reset_code_hash TEXT,
  reset_code_salt TEXT,
  reset_expires_at INTEGER,
  reset_attempts INTEGER NOT NULL DEFAULT 0,
  code_sent_at INTEGER,
  code_send_count INTEGER NOT NULL DEFAULT 0,
  code_send_window_start INTEGER
);
CREATE TABLE IF NOT EXISTS devices (
  id TEXT PRIMARY KEY,
  owner_id INTEGER NOT NULL REFERENCES users(id),
  name TEXT NOT NULL,
  secret_hash TEXT NOT NULL,
  last_state TEXT,
  last_seen INTEGER,
  created_at INTEGER NOT NULL
);
CREATE INDEX IF NOT EXISTS idx_devices_owner ON devices(owner_id);
CREATE TABLE IF NOT EXISTS commands (
  id INTEGER PRIMARY KEY AUTOINCREMENT,
  device_id TEXT NOT NULL REFERENCES devices(id),
  cmd TEXT NOT NULL,
  payload TEXT,
  status TEXT NOT NULL DEFAULT 'pending',
  created_at INTEGER NOT NULL,
  acked_at INTEGER
);
CREATE INDEX IF NOT EXISTS idx_commands_device_status ON commands(device_id, status);
CREATE TABLE IF NOT EXISTS energy_daily (
  device_id TEXT NOT NULL REFERENCES devices(id),
  date TEXT NOT NULL,
  solar_wh REAL NOT NULL DEFAULT 0,
  load_wh REAL NOT NULL DEFAULT 0,
  adapter_wh REAL NOT NULL DEFAULT 0,
  battery_wh REAL NOT NULL DEFAULT 0,
  PRIMARY KEY (device_id, date)
);
CREATE TABLE IF NOT EXISTS auth_attempts (
  ip TEXT NOT NULL,
  window_start INTEGER NOT NULL,
  count INTEGER NOT NULL DEFAULT 0,
  PRIMARY KEY (ip, window_start)
);
