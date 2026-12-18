#!/bin/bash
# End-to-end test, run ON the Jetson: start model 1, freeze + evict it, start
# model 2 in the freed memory, then stop model 2 and thaw model 1. Every
# answer is compared with a baseline produced at temperature 0.
#
# From the host:
#   scp scripts/test_two_models.sh user@jetson:
#   ssh -t user@jetson 'MODEL=/path/to/model.gguf ./test_two_models.sh'
#
#   MODEL   .gguf model (required)
#   LLAMA   llama-server binary (default ~/llama.cpp/build/bin/llama-server)
#   BASE    baseline answer file (default ~/out_base.txt; created if missing)
set -u
: "${MODEL:?set MODEL to the .gguf path}"
LLAMA=${LLAMA:-$HOME/llama.cpp/build/bin/llama-server}
BASE=${BASE:-$HOME/out_base.txt}
D=/sys/kernel/debug/17000000.gpu/swap

sudo -v || exit 1
F=$(sudo find /sys/kernel/debug/nvmap -name free_size | head -1)

start()   { rm -f ~/llama-$1.log; nohup "$LLAMA" -m "$MODEL" -ngl 99 -c 2048 --host 127.0.0.1 --port $1 > ~/llama-$1.log 2>&1 & echo $!; }
wait_ok() { for i in $(seq 150); do curl -s -m 5 localhost:$1/health | grep -q ok && return 0; sleep 2; done; return 1; }
q()       { curl -s -m 300 localhost:$1/completion -d '{"prompt":"Explain what a page table is.","n_predict":64,"temperature":0,"seed":42,"cache_prompt":false}' | python3 -c 'import sys,json; print(json.load(sys.stdin)["content"])'; }
snap()    { grep -E "MemAvailable|SwapCached|CmaFree" /proc/meminfo | tr -s " " | tr "\n" " "; echo "| $(sudo cat "$F" | tr "\n" " ")"; }
same()    { diff -q "$BASE" "$2" >/dev/null && echo "=== $1 SAME" || echo "=== $1 DIFFERENT"; }

P1=$(start 8080)
wait_ok 8080 || { echo "model1 failed"; tail -20 ~/llama-8080.log; exit 1; }
[ -f "$BASE" ] || { q 8080 > "$BASE"; echo "baseline written to $BASE"; }
q 8080 > ~/out_m1_before.txt; same "model1 baseline" ~/out_m1_before.txt
echo "model1 up:      $(snap)"

echo $P1 | sudo tee $D/freeze >/dev/null
echo $P1 | sudo tee $D/evict  >/dev/null
echo "model1 evicted: $(snap)"

P2=$(start 8081)
if wait_ok 8081; then
  echo "model2 up:      $(snap)"
  q 8081 > ~/out_m2.txt; same model2 ~/out_m2.txt
else
  echo "=== model2 FAILED"; grep -E "NvMap|cudaMalloc|failed" ~/llama-8081.log | tail -5
fi
kill $P2 2>/dev/null; sleep 5

time (echo $P1 | sudo tee $D/thaw >/dev/null)
q 8080 > ~/out_m1_after.txt; same "model1 after thaw" ~/out_m1_after.txt
echo "model1 PID: $P1 (still running)"
sudo dmesg | grep -iE 'mmu fault|WARNING|BUG' | tail -5
