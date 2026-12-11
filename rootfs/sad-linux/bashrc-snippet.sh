# ── SAD Linux ──────────────────────────────────────────────────────────
# 打开交互式终端自动跑一次 fastfetch —— 用**简版**配置（14 字段），
# 因为全版 22 字段会让信息块比 17 行的 logo 探出 7 行，视觉上头重脚轻。
#
#   .bashrc 自动执行     → config-lite.jsonc（简版，17 行，和 logo 齐平）
#   手动 sad-fetch       → config.jsonc（全版，22 字段）
#   手动 sad-fetch-lite  → config-lite.jsonc（简版）
#
# 守卫条件：只在交互式 shell 里跑（`[[ $- == *i* ]]`），
#          这样 scp/sftp/非交互 ssh 或管道里不会污染输出。
# 想临时关掉这一次：  SAD_NO_FETCH=1 bash
if [[ $- == *i* ]] && [[ -z "${SAD_NO_FETCH:-}" ]] && command -v fastfetch >/dev/null 2>&1; then
    _sad_cfg="${HOME:-/root}/.config/fastfetch/config-lite.jsonc"
    # 简版配置不存在时退回默认（全版），不至于因为缺文件就啥都不显示
    [ -f "$_sad_cfg" ] || _sad_cfg=""
    if [ -n "$_sad_cfg" ]; then
        fastfetch --config "$_sad_cfg"
    else
        fastfetch
    fi
    unset _sad_cfg
fi
# ───────────────────────────────────────────────────────────────────────
