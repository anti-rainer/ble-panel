#!/bin/bash
PID=$(systemctl show -p MainPID --value btprovd)
echo "=== btprovd pid=$PID ==="
echo "--- cgroup accounting ---"
systemctl show btprovd -p MemoryCurrent -p MemoryPeak -p MemorySwapCurrent -p CPUUsageNSec -p TasksCurrent 2>/dev/null | sed 's/^/  /'

echo
echo "--- /proc/$PID/status (memory fields) ---"
grep -E '^(VmPeak|VmSize|VmHWM|VmRSS|VmData|VmStk|VmExe|VmLib|VmSwap|Threads)' /proc/$PID/status | sed 's/^/  /'

echo
echo "--- smaps_rollup (PSS/USS = 真实独占) ---"
grep -E '^(Rss|Pss|Private_Clean|Private_Dirty|Shared_Clean|Shared_Dirty|Anonymous)' /proc/$PID/smaps_rollup 2>/dev/null | sed 's/^/  /'

echo
echo "--- top 10 by RSS (KB) ---"
ps -eo pid,rss,vsz,pcpu,comm --sort=-rss | head -11

echo
echo "--- total memory ---"
free -m

echo
echo "--- zram swap ---"
zramctl 2>/dev/null || cat /proc/swaps
