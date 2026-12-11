# ── SAD Linux ──────────────────────────────────────────────────────────
# 打开交互式终端就自动跑一次 fastfetch。
# 守卫条件：只在交互式 shell 里跑（`[[ $- == *i* ]]`），
#          这样 scp/sftp/非交互 ssh 或管道里不会污染输出。
# 想临时关掉：  SAD_NO_FETCH=1 bash
# 想看一次：    sad-fetch  （见 setup-sad-linux.sh 装的同名快捷方式）
if [[ $- == *i* ]] && [[ -z "${SAD_NO_FETCH:-}" ]] && command -v fastfetch >/dev/null 2>&1; then
    fastfetch
fi
# ───────────────────────────────────────────────────────────────────────
