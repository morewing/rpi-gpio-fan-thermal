#!/usr/bin/env bash
# 安装 fanctl 为系统级 systemd 服务
# 用法: 在本仓库目录下执行  sudo bash install-fanctl-system.sh
# 说明: 会自动把 unit 里的 User= 换成调用 sudo 的那个用户，无需手工改
set -euo pipefail

SCRIPT_DIR=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
TARGET_USER=${SUDO_USER:-root}
DST_BIN=/usr/local/bin/fanctl
UNIT=/etc/systemd/system/fanctl.service

if [ "$(id -u)" -ne 0 ]; then
    echo "请用 sudo 运行: sudo bash $0" >&2
    exit 1
fi

if [ ! -f "$SCRIPT_DIR/fanctl.c" ]; then
    echo "找不到 fanctl.c，请在本仓库目录下运行" >&2
    exit 1
fi

echo "==> 以 $TARGET_USER 身份编译 fanctl"
if [ "$TARGET_USER" = "root" ]; then
    gcc -O2 -Wall -Wextra -o "$DST_BIN" "$SCRIPT_DIR/fanctl.c"
else
    sudo -u "$TARGET_USER" gcc -O2 -Wall -Wextra -o /tmp/fanctl.build "$SCRIPT_DIR/fanctl.c"
    install -m 755 /tmp/fanctl.build "$DST_BIN"
    rm -f /tmp/fanctl.build
fi
echo "    已安装到 $DST_BIN"

echo "==> 安装 systemd unit（User=$TARGET_USER）"
sed "s|^User=.*|User=$TARGET_USER|" "$SCRIPT_DIR/fanctl.service" > "$UNIT"
systemctl daemon-reload
systemctl enable --now fanctl.service

sleep 2
systemctl --no-pager --lines=0 status fanctl.service || true
echo
echo "完成。常用命令:"
echo "  systemctl status fanctl"
echo "  sudo systemctl restart fanctl"
echo "  sudo journalctl -u fanctl -f"
echo
echo "别忘了把用户加入 gpio 组（跑服务的那个用户）:"
echo "  sudo usermod -aG gpio $TARGET_USER"
