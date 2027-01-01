#!/bin/sh
# install_doc_fonts.sh — Install offline typography for `tinoc doc --html`
# into ~/.tinoc/fonts/ (Inter, Merriweather, Source Code Pro, Cascadia Code).
# All four fonts are open-source under the SIL Open Font License (OFL).

set -eu

FONT_DIR="${TINOC_FONTS:-${HOME}/.tinoc/fonts}"
mkdir -p "$FONT_DIR"

UA="Mozilla/5.0 (X11; Linux x86_64) AppleWebKit/537.36 (KHTML, like Gecko) Chrome/124.0.0.0 Safari/537.36"

fetch_google_woff2() {
    css_url="$1"
    out_file="$2"
    printf "  fetching %s...\n" "$out_file"
    css=$(curl -fsSL -A "$UA" "$css_url")
    # Pick the latin subset URL (last woff2 url in the CSS response)
    url=$(printf "%s\n" "$css" | grep -o 'https://fonts.gstatic.com/[^)]*\.woff2' | tail -n 1)
    if [ -z "$url" ]; then
        printf "  warning: could not find woff2 URL for %s\n" "$out_file" >&2
        return 1
    fi
    curl -fsSL "$url" -o "$FONT_DIR/$out_file"
}

printf "tinoc[FONTS]: installing offline doc fonts into %s\n" "$FONT_DIR"

# 1. Inter (headings & UI)
fetch_google_woff2 "https://fonts.googleapis.com/css2?family=Inter:wght@400&display=swap" "Inter-Regular.woff2"
fetch_google_woff2 "https://fonts.googleapis.com/css2?family=Inter:wght@600&display=swap" "Inter-SemiBold.woff2"

# 2. Merriweather (body prose)
fetch_google_woff2 "https://fonts.googleapis.com/css2?family=Merriweather:wght@400&display=swap" "Merriweather-Regular.woff2"
fetch_google_woff2 "https://fonts.googleapis.com/css2?family=Merriweather:wght@700&display=swap" "Merriweather-Bold.woff2"

# 3. Source Code Pro (code & signatures)
fetch_google_woff2 "https://fonts.googleapis.com/css2?family=Source+Code+Pro:wght@400&display=swap" "SourceCodePro-Regular.woff2"
fetch_google_woff2 "https://fonts.googleapis.com/css2?family=Source+Code+Pro:wght@600&display=swap" "SourceCodePro-SemiBold.woff2"

# 4. Cascadia Code (optional primary mono font)
fetch_google_woff2 "https://fonts.googleapis.com/css2?family=Cascadia+Code:wght@400&display=swap" "CascadiaCode-Regular.woff2" || true

printf "tinoc[FONTS]: done! Installed fonts:\n"
ls -lh "$FONT_DIR"/*.woff2 2>/dev/null || true
printf "\nRun 'tinoc doc std --html' — tinoc will embed these fonts into tinoc-out/doc.html automatically.\n"
