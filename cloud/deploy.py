#!/usr/bin/env python3
"""Deploy battery-switch-cloud Worker with Wrangler.

Authenticates via the Muse Cloudflare connector surrogate, passed to
Wrangler only through its environment (CLOUDFLARE_API_TOKEN). The surrogate
is never printed, logged or written to disk. Outside Muse, set
CLOUDFLARE_API_TOKEN / CLOUDFLARE_ACCOUNT_ID yourself and run
`npx wrangler@4 deploy` directly instead.
"""
import os
import subprocess
import sys

ROOT = os.path.dirname(os.path.abspath(__file__))
env = dict(os.environ)
if "CLOUDFLARE_API_TOKEN" not in env:
    sys.path.insert(0, "/opt/muse/skills/custom-connector-setup/bin")
    from dynamic_credentials import dynamic_credential_entry

    env["CLOUDFLARE_API_TOKEN"] = dynamic_credential_entry("custom.cloudflare")["surrogate"]
    env.setdefault("CLOUDFLARE_ACCOUNT_ID", "10f32c35244f5548e6b00a91d3c4fad6")

result = subprocess.run(
    ["npx", "-y", "wrangler@4", "deploy"] + sys.argv[1:],
    cwd=ROOT, env=env, timeout=600,
)
sys.exit(result.returncode)
