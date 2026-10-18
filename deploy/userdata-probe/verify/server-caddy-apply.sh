#!/bin/sh
# Build the /probe route as a COPY, validate it, prove the diff is ONLY the block,
# and apply+reload ONLY when called with --apply (and only if all checks pass).
# Never restarts Traccar; never touches TLS/ingest/catch-all.
set -u

NEW=/tmp/Caddyfile.new
ORIG=/etc/caddy/Caddyfile

awk 'BEGIN{ins=0} {
  if (!ins && $0 !~ /handle_path/ && $0 ~ /handle \{/) {
    print "\thandle /probe {";
    print "\t\treverse_proxy 127.0.0.1:18099";
    print "\t}";
    print "";
    ins=1;
  }
  print
} END{ if (!ins) exit 7 }' "$ORIG" > "$NEW" || { echo "ANCHOR_NOT_FOUND"; exit 7; }

echo "===NEW_ROUTES==="
grep -nE 'handle|reverse_proxy|respond|redir|key_type|duckdns' "$NEW"

echo "===VALIDATE==="
if ! sudo -n caddy validate --config "$NEW" --adapter caddyfile; then
  echo "VALIDATE_FAILED_NO_CHANGES"
  exit 8
fi

echo "===DIFF==="
diff -u "$ORIG" "$NEW"
REMOVED=$(diff -u "$ORIG" "$NEW" | grep -c '^-[^-]' || true)
ADDED=$(diff -u "$ORIG" "$NEW" | grep -c '^+[^+]' || true)
NEWLINES=$(diff -u "$ORIG" "$NEW" | grep '^+[^+]' | sed 's/^+//')
UNEXPECTED=$(printf '%s\n' "$NEWLINES" | grep -vxF \
  -e '	handle /probe {' \
  -e '		reverse_proxy 127.0.0.1:18099' \
  -e '	}' | grep -c . || true)
echo "DIFF_REMOVED_LINES=$REMOVED"
echo "DIFF_ADDED_LINES=$ADDED"
echo "DIFF_UNEXPECTED_ADDED_LINES=$UNEXPECTED"
# Contract: NOTHING removed, exactly the 3 block lines added, nothing else.
if [ "$REMOVED" -ne 0 ] || [ "$ADDED" -ne 3 ] || [ "$UNEXPECTED" -ne 0 ]; then
  echo "DIFF_NOT_EXACTLY_THE_PROBE_BLOCK -> NO CHANGES"
  exit 9
fi
# And the route ORDER must be: ingest, then probe, then catch-all.
ORDER=$(grep -nE '^\s*(handle_path /ingest\*|handle /probe|handle \{)' "$NEW" | sed 's/:.*//' | tr '\n' ' ')
echo "ROUTE_LINE_ORDER=$ORDER"
INGEST=$(grep -nE '^\s*handle_path /ingest\*' "$NEW" | head -1 | cut -d: -f1)
PROBE=$(grep -nE '^\s*handle /probe' "$NEW" | head -1 | cut -d: -f1)
CATCH=$(grep -nE '^\s*handle \{' "$NEW" | head -1 | cut -d: -f1)
if [ -z "$INGEST" ] || [ -z "$PROBE" ] || [ -z "$CATCH" ] || [ "$INGEST" -ge "$PROBE" ] || [ "$PROBE" -ge "$CATCH" ]; then
  echo "ROUTE_ORDER_WRONG -> NO CHANGES"
  exit 10
fi
echo "ROUTE_ORDER_OK"

if [ "${1:-}" = "--apply" ]; then
  sudo -n cp "$NEW" "$ORIG"
  sudo -n systemctl reload caddy
  sleep 3
  echo "===AFTER_APPLY==="
  systemctl is-active caddy
  sudo -n sha256sum "$ORIG"
  echo "APPLIED=1"
else
  echo "DRY_RUN=1 (pass --apply to write and reload caddy)"
fi
