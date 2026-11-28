#!/usr/bin/env bash
# T2 (IMPROVEMENTS): cppcheck statická analýza — stejná invokace lokálně i v CI.
# False positives potlačuj inline: // cppcheck-suppress <id> ; důvod
set -euo pipefail
cd "$(dirname "$0")/.."

# Verze: CI instaluje apt cppcheck (verze podle ubuntu-latest, starší než 2.19).
# Lokální >=2.19 přidává check dangerousTypeCast. Prošli jsme nálezy (EventLog,
# LogRing CRC, MQTTOfflineBuffer): všechny jsou (const) uint8_t* na adresu
# trivially-copyable POD struktury pro File::read/write nebo CRC — to je
# definované chování (char-typ aliasing je povolen) a layout hlídá
# static_assert/CRC schemaVersion. Proto je check potlačen globálně, ať lokální
# a CI výsledek sedí. Pro reprodukovatelnost skript tiskne použitou verzi.
echo "cppcheck: $(cppcheck --version)" >&2

cppcheck \
  --enable=warning,performance,portability \
  --std=c++17 --language=c++ \
  --inline-suppr \
  --suppress=missingInclude --suppress=missingIncludeSystem \
  --suppress=unknownMacro \
  --suppress=dangerousTypeCast \
  -I include \
  -D USE_CSI=1 -D USE_ETHERNET=1 -D NO_BLUETOOTH=1 \
  -D RADAR_RX_PIN=33 -D RADAR_TX_PIN=32 -D RADAR_OUT_PIN=4 \
  -D 'FW_VERSION="ci"' \
  --error-exitcode=2 \
  --quiet \
  src include/services
