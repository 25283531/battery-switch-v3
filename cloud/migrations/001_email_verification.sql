-- 邮箱验证码注册 + 找回密码（2026-12-13）
-- 对已有 D1 只跑一次；全新库直接用 schema.sql，不要再跑本文件。
ALTER TABLE users ADD COLUMN email_verified INTEGER NOT NULL DEFAULT 0;
ALTER TABLE users ADD COLUMN token_version INTEGER NOT NULL DEFAULT 0;
ALTER TABLE users ADD COLUMN verify_code_hash TEXT;
ALTER TABLE users ADD COLUMN verify_code_salt TEXT;
ALTER TABLE users ADD COLUMN verify_expires_at INTEGER;
ALTER TABLE users ADD COLUMN verify_attempts INTEGER NOT NULL DEFAULT 0;
ALTER TABLE users ADD COLUMN reset_code_hash TEXT;
ALTER TABLE users ADD COLUMN reset_code_salt TEXT;
ALTER TABLE users ADD COLUMN reset_expires_at INTEGER;
ALTER TABLE users ADD COLUMN reset_attempts INTEGER NOT NULL DEFAULT 0;
ALTER TABLE users ADD COLUMN code_sent_at INTEGER;
ALTER TABLE users ADD COLUMN code_send_count INTEGER NOT NULL DEFAULT 0;
ALTER TABLE users ADD COLUMN code_send_window_start INTEGER;
