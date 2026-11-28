#!/usr/bin/env bash
# Compares a racy HGET/compute/HSET loop against atomic Redis EVALSHA execution.
# Usage: ./scripts/race_demo.sh [redis-host] [redis-port] (defaults: 127.0.0.1 6379)

set -euo pipefail

HOST="${1:-127.0.0.1}"
PORT="${2:-6379}"

# Prefer system PATH and fall back to the default Homebrew location.
if command -v redis-cli &>/dev/null; then
    REDIS_CLI="$(command -v redis-cli)"
elif [[ -x /opt/homebrew/bin/redis-cli ]]; then
    REDIS_CLI=/opt/homebrew/bin/redis-cli
else
    echo "ERROR: redis-cli not found. Install with: brew install redis" >&2
    exit 1
fi

cli() { "$REDIS_CLI" -h "$HOST" -p "$PORT" "$@"; }

CAPACITY=10      # burst capacity (tokens)
RATE=5           # refill rate (tokens/second)
COST=1           # cost per request
CLIENTS=16       # parallel subshells
ITERS=20         # requests per client
TTL_MS=60000     # key TTL; outlives the test run

key_naive="rl:demo:naive:tb"
key_lua="rl:demo:lua:tb"

cleanup() {
    cli DEL "$key_naive" "$key_lua" > /dev/null 2>&1 || true
}

run_naive() {
    local key="$key_naive"
    local admitted=0
    for ((i = 0; i < ITERS; i++)); do
        local tokens
        tokens=$(cli HGET "$key" tokens 2>/dev/null)

        # Uninitialized key starts at full burst capacity.
        if [[ -z "$tokens" || "$tokens" == "(nil)" ]]; then
            tokens=$CAPACITY
        fi

        if (( tokens > CAPACITY )); then tokens=$CAPACITY; fi

        if (( tokens >= COST )); then
            local new=$(( tokens - COST ))
            # Race window: concurrent clients between HGET and here observe the old balance.
            cli HSET "$key" tokens "$new" ts 0 > /dev/null
            admitted=$(( admitted + 1 ))
        fi
    done
    echo "$admitted"
}

# Load the script once so parallel subshells can invoke it by SHA1.
SCRIPT_PATH="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)/lua/token_bucket.lua"
SCRIPT_BODY="$(cat "$SCRIPT_PATH")"

load_script() {
    cli SCRIPT LOAD "$SCRIPT_BODY"
}

run_lua() {
    local sha="$1"
    local key="$key_lua"
    local admitted=0
    for ((i = 0; i < ITERS; i++)); do
        local result
        result=$(cli EVALSHA "$sha" 1 "$key" "$CAPACITY" "$RATE" "$COST" "$TTL_MS" 2>/dev/null)
        # First line of redis-cli's array output holds the allowed flag (1 or 0).
        local allowed
        allowed=$(printf '%s\n' "$result" | sed -n '1p' | tr -dc '0-9')
        if [[ "$allowed" == "1" ]]; then
            admitted=$(( admitted + 1 ))
        fi
    done
    echo "$admitted"
}

echo "=== Phase 3 race demonstration ==="
echo "Redis:  $HOST:$PORT"
echo "Config: capacity=$CAPACITY, rate=${RATE}/s, cost=$COST, clients=$CLIENTS, iters=$ITERS"
echo ""

if ! cli PING > /dev/null 2>&1; then
    echo "ERROR: cannot reach Redis at $HOST:$PORT" >&2
    echo "Start it with: docker-compose -f deploy/docker-compose.yml up -d" >&2
    exit 1
fi

cleanup

echo "--- Naive GET/compute/SET ---"
echo "(race window between HGET and HSET lets parallel clients see the same count)"
echo ""

naive_start=$(date +%s)
declare -a naive_pids
declare -a naive_tmpfiles

for ((c = 0; c < CLIENTS; c++)); do
    tmp=$(mktemp)
    naive_tmpfiles+=("$tmp")
    (run_naive > "$tmp") &
    naive_pids+=($!)
done
for pid in "${naive_pids[@]}"; do wait "$pid"; done
naive_end=$(date +%s)

naive_total=0
for f in "${naive_tmpfiles[@]}"; do
    n=$(cat "$f")
    naive_total=$(( naive_total + n ))
    rm -f "$f"
done

echo "Naive admitted:  $naive_total  (capacity was $CAPACITY — expect over-admission)"
echo ""

cleanup

echo "--- Lua EVALSHA (atomic) ---"
echo "(each call is one indivisible operation inside Redis; no interleaving possible)"
echo ""

sha=$(load_script)
echo "Script SHA1: $sha"
echo ""

lua_start=$(date +%s)
declare -a lua_pids
declare -a lua_tmpfiles

for ((c = 0; c < CLIENTS; c++)); do
    tmp=$(mktemp)
    lua_tmpfiles+=("$tmp")
    (run_lua "$sha" > "$tmp") &
    lua_pids+=($!)
done
for pid in "${lua_pids[@]}"; do wait "$pid"; done
lua_end=$(date +%s)

lua_total=0
for f in "${lua_tmpfiles[@]}"; do
    n=$(cat "$f")
    lua_total=$(( lua_total + n ))
    rm -f "$f"
done

lua_duration=$(( lua_end - lua_start ))
lua_bound=$(( CAPACITY + RATE * lua_duration ))

echo "Lua admitted:    $lua_total"
echo "Bound (B+r*T):   $lua_bound  (B=$CAPACITY + r=$RATE x T=${lua_duration}s)"
if (( lua_total <= lua_bound )); then
    echo "PASS: Lua count is within the token-bucket bound."
else
    echo "FAIL: Lua count exceeded bound — check the script." >&2
    exit 1
fi

echo ""
echo "=== TTL check ==="
echo "PTTL on Lua key (must be a positive number, not -1 or -2):"
cli PTTL "$key_lua"

cleanup
echo ""
echo "Done."
