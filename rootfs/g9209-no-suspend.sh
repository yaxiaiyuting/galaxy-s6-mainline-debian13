#!/bin/bash
# G9209: 禁止一切自动挂起/休眠/熄屏，并将电源键交给 powerkeyd 处理
# 问题：手机放一天不动后显示不亮 —— GNOME 空闲 suspend，
#       而本项目 suspend/resume 没移植好，唤不醒。
#       同时 logind 若设 HandlePowerKey=lock，会在灭屏唤醒时与 powerkeyd
#       冲突（唤醒 200ms 后又被重新锁屏熄屏），因此必须设为 ignore。
set -eu

export XDG_RUNTIME_DIR=/run/user/0
export DBUS_SESSION_BUS_ADDRESS=unix:path=/run/user/0/bus

# 1. GNOME 电源设置（仅当用户会话总线已就绪时应用，避免开机早于 gdm 报错）
if [ -S /run/user/0/bus ]; then
    gsettings set org.gnome.settings-daemon.plugins.power sleep-inactive-ac-type 'nothing' || true
    gsettings set org.gnome.settings-daemon.plugins.power sleep-inactive-battery-type 'nothing' || true
    gsettings set org.gnome.settings-daemon.plugins.power sleep-inactive-ac-timeout 0 || true
    gsettings set org.gnome.settings-daemon.plugins.power sleep-inactive-battery-timeout 0 || true
    gsettings set org.gnome.settings-daemon.plugins.power power-button-action 'nothing' || true
fi

# 2. dconf 系统默认
mkdir -p /etc/dconf/db/local.d
cat > /etc/dconf/db/local.d/00-g9209-power << 'DC'
# G9209 电源/锁屏策略
[org/gnome/settings-daemon/plugins/power]
sleep-inactive-ac-type='nothing'
sleep-inactive-battery-type='nothing'
sleep-inactive-ac-timeout=0
sleep-inactive-battery-timeout=0
power-button-action='nothing'

[org/gnome/desktop/session]
idle-delay=uint32 0

[org/gnome/desktop/screensaver]
lock-enabled=true
lock-delay=uint32 0
idle-activation-enabled=false

[org/gnome/desktop/lockdown]
disable-lock-screen=false
DC
dconf update 2>/dev/null || true

# 3. 系统级 mask
systemctl mask sleep.target suspend.target hibernate.target hybrid-sleep.target >/dev/null 2>&1 || true

# 4. logind：短按电源键交给 powerkeyd，避免唤醒瞬间被 logind 再次锁屏；长按仍关机
changed=0
if [ -f /etc/systemd/logind.conf ] && grep -qE '^HandlePowerKey=lock$' /etc/systemd/logind.conf; then
    sed -i 's/^HandlePowerKey=lock$/HandlePowerKey=ignore/' /etc/systemd/logind.conf
    changed=1
fi

mkdir -p /etc/systemd/logind.conf.d
cat > /etc/systemd/logind.conf.d/99-g9209-powerkey.conf.tmp << 'LD'
[Login]
HandlePowerKey=ignore
HandlePowerKeyLongPress=poweroff
HandleSuspendKey=ignore
HandleHibernateKey=ignore
HandleLidSwitch=ignore
IdleAction=ignore
LD
if ! cmp -s /etc/systemd/logind.conf.d/99-g9209-powerkey.conf.tmp /etc/systemd/logind.conf.d/99-g9209-powerkey.conf 2>/dev/null; then
    mv /etc/systemd/logind.conf.d/99-g9209-powerkey.conf.tmp /etc/systemd/logind.conf.d/99-g9209-powerkey.conf
    changed=1
else
    rm -f /etc/systemd/logind.conf.d/99-g9209-powerkey.conf.tmp
fi

if [ "$changed" -eq 1 ]; then
    systemctl reload systemd-logind 2>/dev/null || true
fi

echo "G9209 no-suspend configured (HandlePowerKey=ignore, powerkeyd owns short press)"
