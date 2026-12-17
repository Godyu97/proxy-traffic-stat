#!/usr/bin/env bash
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ROOT_DIR="$(cd "$SCRIPT_DIR/.." && pwd)"

SING_BOX_BIN="/etc/v2ray-agent/sing-box/sing-box"
SING_BOX_CONF="/etc/v2ray-agent/sing-box/conf/config.json"
SING_BOX_CONF_DIR="/etc/v2ray-agent/sing-box/conf/config"
CLASH_FRAG="$SING_BOX_CONF_DIR/99_clash_api.json"

ETC_DIR="/etc/proxy-traffic-stat"
LIB_DIR="/var/lib/proxy-traffic-stat"
COLLECTOR_BIN="/usr/local/libexec/proxy-traffic-collector"
STAT_BIN="/usr/local/bin/proxy-traffic-stat"
CLASH_PORT="19090"

if [[ $EUID -ne 0 ]]; then
  echo "Error: must run as root" >&2
  exit 1
fi

for cmd in gcc python3 systemctl; do
  if ! command -v "$cmd" >/dev/null 2>&1; then
    echo "Error: missing required command: $cmd" >&2
    exit 1
  fi
done

if [[ ! -x "$SING_BOX_BIN" || ! -f "$SING_BOX_CONF" || ! -d "$SING_BOX_CONF_DIR" ]]; then
  echo "Error: sing-box installation not found at expected path /etc/v2ray-agent/sing-box" >&2
  exit 1
fi

mkdir -p "$ETC_DIR" "$LIB_DIR" /usr/local/libexec
chmod 700 "$ETC_DIR"
chmod 755 "$LIB_DIR"

CONF_FILE="$ETC_DIR/collector.conf"
if [[ -f "$CONF_FILE" ]]; then
  SECRET="$(grep -E '^CLASH_SECRET=' "$CONF_FILE" | head -n1 | cut -d= -f2- || true)"
fi
if [[ -z "${SECRET:-}" ]]; then
  SECRET="$(python3 -c 'import secrets; print(secrets.token_hex(16))')"
fi

cat >"$CONF_FILE" <<EOF
CLASH_HOST=127.0.0.1
CLASH_PORT=${CLASH_PORT}
CLASH_SECRET=${SECRET}
DB_PATH=${LIB_DIR}/stats.db
INBOUND_USERS_PATH=${ETC_DIR}/inbound_users.tsv
POLL_MS=1000
FLUSH_SEC=300
EOF
chmod 600 "$CONF_FILE"

# Generate inbound -> user mapping from existing sing-box inbounds (read-only)
python3 - <<'PY' "$SING_BOX_CONF" "$ETC_DIR/inbound_users.tsv"
import json, sys
conf_path, out_path = sys.argv[1], sys.argv[2]
c = json.load(open(conf_path))
lines = []
for idx, ib in enumerate(c.get("inbounds", [])):
    itype = ib.get("type") or ""
    itag = ib.get("tag")
    tag_key = f"{itype}/{itag if itag else idx}"
    users = ib.get("users") or []
    if len(users) == 1 and isinstance(users[0], dict):
        uname = users[0].get("name") or users[0].get("username") or ""
        if uname:
            lines.append(f"{tag_key}\t{uname}")
with open(out_path, "w") as f:
    for ln in lines:
        f.write(ln + "\n")
PY
chmod 600 "$ETC_DIR/inbound_users.tsv"

# Safely configure sing-box clash_api with automatic backup & rollback
NEED_SINGBOX_RESTART=0
if [[ ! -f "$CLASH_FRAG" ]] || ! grep -q "$SECRET" "$CLASH_FRAG" 2>/dev/null; then
  BAK_PATH="${SING_BOX_CONF}.bak.$(date +%Y%m%d%H%M%S)"
  cp -a "$SING_BOX_CONF" "$BAK_PATH"
  echo "Backed up sing-box config to $BAK_PATH"

  cat >"$CLASH_FRAG" <<EOF
{
  "experimental": {
    "clash_api": {
      "external_controller": "127.0.0.1:${CLASH_PORT}",
      "secret": "${SECRET}"
    }
  }
}
EOF
  chmod 600 "$CLASH_FRAG"

  rollback() {
    echo "Config check failed; rolling back sing-box config..." >&2
    cp -a "$BAK_PATH" "$SING_BOX_CONF"
    rm -f "$CLASH_FRAG"
    systemctl restart sing-box || true
  }

  if ! "$SING_BOX_BIN" merge "$SING_BOX_CONF" -C "$SING_BOX_CONF_DIR"; then
    rollback
    exit 1
  fi
  chmod 600 "$SING_BOX_CONF"

  if ! "$SING_BOX_BIN" check -c "$SING_BOX_CONF"; then
    rollback
    exit 1
  fi
  NEED_SINGBOX_RESTART=1
fi

if [[ "$NEED_SINGBOX_RESTART" -eq 1 ]]; then
  systemctl restart sing-box
  sleep 1
  systemctl is-active --quiet sing-box
fi

# Build C binaries
make -C "$ROOT_DIR" clean all
install -m 0755 "$ROOT_DIR/proxy-traffic-collector" "$COLLECTOR_BIN"
install -m 0755 "$ROOT_DIR/proxy-traffic-stat" "$STAT_BIN"

# Initialize DB permissions (readable by local/SSH users for read-only stat CLI)
touch "$LIB_DIR/stats.db"
chmod 644 "$LIB_DIR/stats.db"

cat >/etc/systemd/system/proxy-traffic-collector.service <<EOF
[Unit]
Description=Lightweight Proxy Traffic Collector (sing-box clash_api)
After=network.target sing-box.service
Wants=sing-box.service

[Service]
Type=simple
ExecStart=${COLLECTOR_BIN} --config ${CONF_FILE}
ExecReload=/bin/kill -HUP \$MAINPID
Restart=on-failure
RestartSec=3
MemoryMax=15M
MemoryHigh=12M
NoNewPrivileges=yes
PrivateTmp=yes

[Install]
WantedBy=multi-user.target
EOF

cat >/etc/systemd/system/proxy-traffic-archive.service <<EOF
[Unit]
Description=Daily Top-10 Proxy Traffic Archiver and 30-day Pruner
After=local-fs.target

[Service]
Type=oneshot
ExecStart=${COLLECTOR_BIN} --config ${CONF_FILE} --archive-now
EOF

cat >/etc/systemd/system/proxy-traffic-archive.timer <<EOF
[Unit]
Description=Run Proxy Traffic Top-10 Archiver Daily

[Timer]
OnCalendar=*-*-* 00:05:00
Persistent=true

[Install]
WantedBy=timers.target
EOF

cat >/etc/logrotate.d/proxy-traffic-stat <<'EOF'
/etc/v2ray-agent/sing-box/conf/box.log {
    daily
    rotate 1
    maxsize 1M
    missingok
    notifempty
    copytruncate
    compress
}
EOF

systemctl daemon-reload
systemctl enable --now proxy-traffic-collector.service
systemctl enable --now proxy-traffic-archive.timer

echo "Installation complete."
