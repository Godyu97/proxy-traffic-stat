#!/usr/bin/env bash
set -euo pipefail

SING_BOX_BIN="/etc/v2ray-agent/sing-box/sing-box"
SING_BOX_CONF="/etc/v2ray-agent/sing-box/conf/config.json"
SING_BOX_CONF_DIR="/etc/v2ray-agent/sing-box/conf/config"
CLASH_FRAG="$SING_BOX_CONF_DIR/99_clash_api.json"

if [[ $EUID -ne 0 ]]; then
  echo "Error: must run as root" >&2
  exit 1
fi

systemctl disable --now proxy-traffic-archive.timer 2>/dev/null || true
systemctl disable --now proxy-traffic-collector.service 2>/dev/null || true
rm -f /etc/systemd/system/proxy-traffic-collector.service \
      /etc/systemd/system/proxy-traffic-archive.service \
      /etc/systemd/system/proxy-traffic-archive.timer
systemctl daemon-reload

if [[ -f "$CLASH_FRAG" ]]; then
  BAK_PATH="${SING_BOX_CONF}.pre_uninstall.$(date +%Y%m%d%H%M%S)"
  cp -a "$SING_BOX_CONF" "$BAK_PATH"
  rm -f "$CLASH_FRAG"
  if [[ -x "$SING_BOX_BIN" && -d "$SING_BOX_CONF_DIR" ]]; then
    "$SING_BOX_BIN" merge "$SING_BOX_CONF" -C "$SING_BOX_CONF_DIR"
    chmod 600 "$SING_BOX_CONF"
    "$SING_BOX_BIN" check -c "$SING_BOX_CONF"
    systemctl restart sing-box
  fi
fi

rm -f /usr/local/bin/proxy-traffic-stat \
      /usr/local/libexec/proxy-traffic-collector \
      /etc/logrotate.d/proxy-traffic-stat
rm -rf /etc/proxy-traffic-stat /var/lib/proxy-traffic-stat

echo "Uninstallation and cleanup complete."
