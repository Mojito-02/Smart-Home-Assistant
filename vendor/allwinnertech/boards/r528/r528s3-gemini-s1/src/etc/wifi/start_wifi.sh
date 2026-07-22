#!/bin/sh
set +e

echo "[wifi] start_wifi"

WAPI_CONF="/data/etc/wifi/wapi.conf"
IFACE="wlan0"

if [ ! -f "$WAPI_CONF" ]; then
    echo "[wifi] missing $WAPI_CONF"
    exit 1
fi

ifup "$IFACE"
sleep 1

echo "[wifi] disconnect"
wapi disconnect "$IFACE"
sleep 1

# 关闭省电
echo "[wifi] disable power save"
wapi power_save "$IFACE" off

echo "[wifi] reconnecting from $WAPI_CONF"
wapi reconnect "$IFACE"

# 等待 WLAN ready
sleep 5

# 尝试 DHCP（最多尝试 3 次）
for i in 1 2 3; do
    echo "[wifi] DHCP renew try $i"
    renew "$IFACE"
    if [ "$?" = "0" ]; then
        break
    fi
    sleep 2
done

# 显示最终配置
wapi show "$IFACE"
echo "[wifi] wifi startup done"
