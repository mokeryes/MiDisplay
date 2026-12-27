#!/bin/zsh
# Single PID only. No window titles, process paths or user data.
set -eu
pid=${1:?supply PID}
print 'sample,rss_kib,cpu_percent,cumulative_cpu'
for (( i=1; i<=${2:-30}; i++ )); do
  row=$(ps -p "$pid" -o rss=,pcpu=,time=) || exit 1
  echo "$row" | awk -v i="$i" '{print i "," $1 "," $2 "," $3}'
  sleep 1
done
