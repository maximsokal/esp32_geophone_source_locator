#!/usr/bin/env bash
# Isolated, attended bench only. Recording must be inhibited throughout.
set -euo pipefail
if [[ $# != 2 || ! $1 =~ ^--(idle-only|archive)$ || ! $2 =~ ^(schedutil|ondemand)$ ]]; then
  echo 'Usage: bash cpufreq-ab.bash --idle-only|--archive schedutil|ondemand' >&2
  exit 2
fi
kind=$1
target=$2
p=/sys/devices/system/cpu/cpufreq/policy0
g=$p/scaling_governor
res=$p/stats/time_in_state
available=$p/scaling_available_governors
baseline=$(cat "$g")
bounds() { cat "$p/scaling_min_freq" "$p/scaling_max_freq"; }
limits=$(bounds)
ready() {
  systemctl is-active --quiet pb2-storage.service &&
    [[ $(cat "$g") == "$1" && $(bounds) == "$limits" ]]
}
[[ $(echo /sys/devices/system/cpu/cpufreq/policy*) == "$p" ]]
[[ $(cat "$p/scaling_driver") == cpufreq-dt ]]
[[ $baseline =~ ^(performance|schedutil|ondemand)$ && $baseline != "$target" ]]
grep -q '[0-9]' "$res"
ready "$baseline"
echo "Baseline $baseline, candidate $target, limits (kHz) $limits"
if ! grep -qw "$target" "$available"; then
  [[ $target == ondemand && ! -d /sys/module/cpufreq_ondemand ]]
  magic=$(modinfo -F vermagic cpufreq_ondemand)
  if [[ ${magic%% *} != "$(uname -r)" ]]; then
    echo "cpufreq_ondemand does not match the running kernel: $magic" >&2
    exit 1
  fi
  echo 'Will temporarily load cpufreq_ondemand after baseline.'
fi
tmp=$(mktemp -d)
owned=0
changed=0
busy=0
set_policy() {
  printf '%s\n' "$1" | sudo tee "$g" >/dev/null || return 1
  [[ $(cat "$g") == "$1" ]]
}
restore() {
  local rc=$?
  trap - EXIT
  trap '' INT TERM HUP
  rm -f "$tmp/start" "$tmp/end" && rmdir "$tmp" || rc=1
  if (( changed )); then
    if (( busy )) || [[ $(cat "$g") != "$target" && $(cat "$g") != "$baseline" ]]; then
      echo "Manual recovery required after idle: $baseline (module owned=$owned)" >&2
      exit 1
    fi
    set_policy "$baseline" || { echo "RESTORE FAILED: $baseline" >&2; exit 1; }
    echo "Restored $baseline"
  fi
  if (( owned )); then
    sudo modprobe -r cpufreq_ondemand || { echo 'Module removal failed' >&2; exit 1; }
  fi
  ready "$baseline" || { echo 'Check service, policy and limits' >&2; exit 1; }
  exit "$rc"
}
trap restore EXIT
trap 'exit 1' HUP INT TERM
window() {
  local label=$1
  ready "$mode"
  cat /sys/class/thermal/thermal_zone*/temp
  cat "$res" > "$tmp/start"
  echo "$(date +%s.%N) $mode $label START"
  if [[ $label == IDLE ]]; then
    sleep 300
  else
    busy=1
    read -r -p 'Start archive job. Type DONE when finished and idle: ' answer
    [[ $answer == DONE ]]
    busy=0
  fi
  echo "$(date +%s.%N) $mode $label END"
  cat "$res" > "$tmp/end"
  cat /sys/class/thermal/thermal_zone*/temp
  ready "$mode"
  awk 'NF!=2 || $1!~/^[0-9]+$/ || $2!~/^[0-9]+$/ {bad=1;next}
    NR==FNR {if ($1 in a) bad=1; a[$1]=$2; next}
    !($1 in a) || $2<a[$1] {bad=1; next}
    {d[$1]=$2-a[$1]; total+=d[$1]; delete a[$1]}
    END {for(k in a) bad=1; if(bad || total<=0) exit 1
         for(k in d) printf "%s kHz %d ticks %.2f%%\n",k,d[k],100*d[k]/total}' "$tmp/start" "$tmp/end"
}
for mode in "$baseline" "$target"; do
  read -r -p "Thermally cleared, exclusive idle bench, recording inhibited? Type YES for $mode: " ok
  [[ $ok == YES ]]
  if [[ $mode == "$target" ]]; then
    sudo -v
    ready "$baseline"
    if ! grep -qw "$target" "$available"; then
      [[ $target == ondemand && ! -d /sys/module/cpufreq_ondemand ]]
      sudo modprobe --first-time cpufreq_ondemand
      owned=1
      grep -qw "$target" "$available"
    fi
    ready "$baseline"
    changed=1
    set_policy "$target"
  fi
  read -r -p 'Enter once thermally stable: '
  window IDLE
  if [[ $kind == --archive ]]; then
    if [[ $mode == "$target" ]]; then sudo -v; fi
    window LOAD
  fi
done

