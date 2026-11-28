#!/bin/bash
# Upload web interface to ESP32 LittleFS via HTTP
# Usage: ./tools/upload_www.sh [host] [user] [pass]
#
# Uploads dist/index.html.gz (built by tools/build_web.py) and uploads to /index.html.gz
# After upload, device serves the LittleFS version (smaller, faster)
# Revert to PROGMEM: curl -X DELETE http://host/api/www -u user:pass

HOST="${1:-192.168.X.X}"
USER="${2:-admin}"
PASS="${3:-admin}"

GZ="dist/index.html.gz"

echo "==> Building $GZ from web/src/ ..."
python3 tools/build_web.py >/dev/null || { echo "ERROR: tools/build_web.py failed — run from project root"; exit 1; }
GZ_SIZE=$(wc -c < "$GZ")
echo "    GZ size:   ${GZ_SIZE} bytes"

echo "==> Uploading to http://${HOST}/api/www/upload ..."
HTTP_CODE=$(curl -s -o /tmp/upload_response.txt -w "%{http_code}" \
    -u "${USER}:${PASS}" \
    -X POST \
    -F "file=@${GZ};filename=index.html.gz" \
    "http://${HOST}/api/www/upload")

RESPONSE=$(cat /tmp/upload_response.txt)
echo "    HTTP ${HTTP_CODE}: ${RESPONSE}"

if [ "$HTTP_CODE" = "200" ]; then
    echo ""
    echo "==> Verifying..."
    curl -s -u "${USER}:${PASS}" "http://${HOST}/api/www/info" | python3 -m json.tool 2>/dev/null || \
    curl -s -u "${USER}:${PASS}" "http://${HOST}/api/www/info"
    echo ""
    echo "✓ Done — GUI now served from LittleFS"
    echo "  Revert: curl -X DELETE http://${HOST}/api/www -u ${USER}:${PASS}"
else
    echo "✗ Upload failed"
    exit 1
fi

rm -f "$TMP" "$GZ" /tmp/upload_response.txt
