#!/usr/bin/env bash
# Requires the pinned Wrangler installation. No Cloudflare account needed.
set -euo pipefail
release=$(cd "$(dirname "$0")" && pwd)
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
mkdir -p "$tmp/site/dist" "$tmp/home" "$tmp/wrangler/node_modules/.bin"
cp "$release"/{deploy-site,lib}.sh "$tmp/"
printf 'Sample site\n' > "$tmp/site/dist/index.html"
cat > "$tmp/site/worker.js" <<'JS'
import page from "./dist/index.html" with { type: "text" };
export default { fetch() { return new Response(page); } };
JS

# The build must reject imports before it can produce an artifact.
if node --experimental-vm-modules "$release/site-worker.mjs" "$tmp/site/worker.js" 2>"$tmp/error"; then
  echo "Unexpectedly accepted a Worker with imports." >&2
  exit 1
fi
grep -q 'without imports' "$tmp/error"

# Even a malformed artifact must reach the uploader unchanged. Exercise the
# real CLI in dry-run mode with a clean home directory and dummy credentials.
cat > "$tmp/wrangler/node_modules/.bin/wrangler" <<'SH'
#!/usr/bin/env bash
set -euo pipefail
test -z "${ACTIONS_ID_TOKEN_REQUEST_TOKEN-}${ACTIONS_ID_TOKEN_REQUEST_URL-}${ACTIONS_RUNTIME_TOKEN-}"
exec "$CLI" "$@" --dry-run --outdir "$OUT"
SH
chmod +x "$tmp/wrangler/node_modules/.bin/wrangler"
env -i PATH="$PATH" HOME="$tmp/home" CI=true \
  CLI="$release/wrangler/node_modules/.bin/wrangler" OUT="$tmp/out" \
  ACTIONS_ID_TOKEN_REQUEST_TOKEN=test ACTIONS_ID_TOKEN_REQUEST_URL=test ACTIONS_RUNTIME_TOKEN=test \
  CLOUDFLARE_ACCOUNT_ID=00000000000000000000000000000000 CLOUDFLARE_API_TOKEN=test \
  bash "$tmp/deploy-site.sh" dev "$tmp/site"
cmp "$tmp/site/worker.js" "$tmp/out/worker.js"
test -z "$(find "$tmp/out" -type f ! -name worker.js ! -name README.md -print -quit)"
