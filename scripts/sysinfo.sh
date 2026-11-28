#!/bin/bash
# Records the benchmark machine and toolchain versions.
#   environment/system-info.txt : CPU, P/E cores, RAM, storage, macOS, kernel, ulimits, power state
#   environment/versions.txt    : compiler / runtime / tool versions
# usage: scripts/sysinfo.sh
set -u
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
OUT="$ROOT/environment"
mkdir -p "$OUT"
SI="$OUT/system-info.txt"
VF="$OUT/versions.txt"

sec() { printf '\n## %s\n' "$1"; }
sc() { sysctl -n "$1" 2>/dev/null || echo "n/a"; }

{
  echo "# System info (generated $(date -u +%Y-%m-%dT%H:%M:%SZ) by scripts/sysinfo.sh)"
  sec "Host"
  echo "model:            $(sc hw.model)"
  echo "hostname:         (redacted)"
  sec "CPU"
  echo "brand:            $(sc machdep.cpu.brand_string)"
  echo "physical cores:   $(sc hw.physicalcpu)"
  echo "logical cores:    $(sc hw.logicalcpu)"
  n=$(sc hw.nperflevels)
  echo "perf levels:      $n"
  if [ "$n" != "n/a" ]; then
    i=0
    while [ "$i" -lt "$n" ]; do
      echo "perflevel$i:       name=$(sc hw.perflevel$i.name) physical=$(sc hw.perflevel$i.physicalcpu) logical=$(sc hw.perflevel$i.logicalcpu) l1d=$(sc hw.perflevel$i.l1dcachesize) l2=$(sc hw.perflevel$i.l2cachesize) cpus_per_l2=$(sc hw.perflevel$i.cpusperl2)"
      i=$((i + 1))
    done
  fi
  echo "cacheline:        $(sc hw.cachelinesize)"
  echo "page size:        $(sc hw.pagesize)"
  sec "Memory"
  mem=$(sc hw.memsize)
  echo "hw.memsize:       $mem bytes ($((mem / 1073741824)) GiB)"
  vm_stat 2>/dev/null | head -6
  echo "swap:             $(sc vm.swapusage)"
  sec "Storage (diskutil info /)"
  diskutil info / 2>/dev/null | grep -E 'Device Node|File System Personality|Volume Name|Disk Size|Container Total Space|Container Free Space|Volume Free Space|Solid State|Protocol|Device / Media Name|SMART' | sed 's/^ *//'
  sec "OS"
  sw_vers 2>/dev/null
  echo "kernel:           $(uname -srvm)"
  echo "boot time:        $(sc kern.boottime)"
  sec "Limits"
  echo "ulimit -n (soft): $(ulimit -Sn)   (hard): $(ulimit -Hn)"
  echo "ulimit -u (soft): $(ulimit -Su)   (hard): $(ulimit -Hu)"
  echo "ulimit -s:        $(ulimit -s)"
  echo "kern.maxfiles:          $(sc kern.maxfiles)"
  echo "kern.maxfilesperproc:   $(sc kern.maxfilesperproc)"
  echo "kern.maxproc:           $(sc kern.maxproc)"
  echo "kern.ipc.somaxconn:     $(sc kern.ipc.somaxconn)"
  echo "ephemeral port range:   $(sc net.inet.ip.portrange.first)-$(sc net.inet.ip.portrange.last)"
  echo "tcp msl (ms):           $(sc net.inet.tcp.msl)"
  sec "Power"
  pmset -g batt 2>/dev/null | head -3
  lpm=$(pmset -g 2>/dev/null | awk '/lowpowermode|powermode/ {print $1"="$2}' | tr '\n' ' ')
  echo "low power / power mode: ${lpm:-not reported}"
  pmset -g 2>/dev/null | grep -E '^ *(sleep|displaysleep|disksleep|highpowermode|powernap) ' | sed 's/^ */pmset: /'
  echo "thermal:"
  pmset -g therm 2>/dev/null | sed 's/^/  /'
  sec "Load at capture time"
  uptime
} > "$SI" 2>&1

ver() { # name, command...
  local name="$1"; shift
  local out
  if out=$("$@" 2>&1 | head -1) && [ -n "$out" ]; then
    printf '%-14s %s\n' "$name" "$out"
  else
    printf '%-14s %s\n' "$name" "not found"
  fi
}
have() { command -v "$1" >/dev/null 2>&1; }

{
  echo "# Toolchain versions (generated $(date -u +%Y-%m-%dT%H:%M:%SZ) by scripts/sysinfo.sh)"
  have clang && ver clang clang --version || echo "clang          not found"
  have clang++ && ver clang++ clang++ --version
  have xcrun && printf '%-14s %s\n' "xcode-sdk" "$(xcrun --show-sdk-version 2>/dev/null)"
  have rustc && ver rustc rustc --version || echo "rustc          not found"
  have cargo && ver cargo cargo --version || echo "cargo          not found"
  have go && ver go go version || echo "go             not found"
  have node && ver node node --version || echo "node           not found"
  have npm && ver npm npm --version || echo "npm            not found"
  if [ -x "$ROOT/src/typescript/node_modules/.bin/tsc" ]; then
    ver tsc "$ROOT/src/typescript/node_modules/.bin/tsc" --version
  elif have tsc; then
    ver "tsc(global)" tsc --version
  else
    echo "tsc            not found (src/typescript/node_modules not installed)"
  fi
  have python3.15 && ver python3.15 python3.15 -VV || echo "python3.15     not found"
  have python3 && ver "python3" python3 --version
  if have python3.15; then
    printf '%-14s %s\n' "numpy" "$(python3.15 -c 'import numpy;print(numpy.__version__)' 2>/dev/null || echo 'not installed for python3.15')"
  fi
  have uv && ver uv uv --version || echo "uv             not found"
  have hyperfine && ver hyperfine hyperfine --version || echo "hyperfine      not found"
  have oha && ver oha oha --version || echo "oha            not found"
  if have postgres; then ver postgres postgres --version
  elif have pg_ctl; then ver postgres pg_ctl --version
  else
    pg=$(ls -d /opt/homebrew/opt/postgresql@*/bin/postgres 2>/dev/null | tail -1)
    [ -n "$pg" ] && ver postgres "$pg" --version || echo "postgres       not found"
  fi
  have redis-server && ver redis redis-server --version || echo "redis          not found"
  have nats-server && ver nats-server nats-server --version || echo "nats-server    not found"
  have protoc && ver protoc protoc --version || echo "protoc         not found"
  have cmake && ver cmake cmake --version
  have brew && printf '%-14s %s\n' "homebrew" "$(brew --version 2>/dev/null | head -1)"
} > "$VF" 2>&1

echo "wrote $SI"
echo "wrote $VF"
