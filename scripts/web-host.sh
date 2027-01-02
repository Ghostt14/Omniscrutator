# Sourced by the web hosts' build scripts. Stages the desktop sources beside a host package, so the
# app itself is built unmodified and the checkout stays clean.
# Usage: build_web_host <host dir> <package> <out.wasm> [build flags...]
build_web_host() {
    local host="$1" package="$2" out="$3" work dir name
    shift 3
    work="$(mktemp -d "${TMPDIR:-/tmp}/web-host.XXXXXXXX")"
    trap 'rm -rf "$work"' RETURN
    mkdir -p "$work"/{src,web,libs/ui/examples}
    cp "$host"/*.blood "$work/web/"
    cp -R "$ROOT/src/." "$work/src/"
    for dir in "$ROOT"/libs/*; do
        [[ -f "$dir/package.blood" ]] || continue
        name="$(basename "$dir")"
        mkdir -p "$work/libs/$name"
        if [[ "$name" == "switchblade_crypto" ]]; then
            cp "$ROOT"/tools/web/crypto_stub/*.blood "$work/libs/$name/"
        else
            cp "$dir"/*.blood "$work/libs/$name/"
        fi
    done
    cp "$ROOT"/libs/ui/examples/*.blood "$work/libs/ui/examples/"
    printf '%s\n' 'Workspace { members: ["libs/*", "src", "web"] }' > "$work/workspace.blood"
    (cd "$work" && "$BLOOD" pkg lock && "$BLOOD" --db .blood/store build "$package" --cdylib --target wasm32-unknown-unknown "$@" -o "$out")
    chmod 644 "$out"
}