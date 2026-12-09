#!/usr/bin/env bash
# Tests hôte de la persistance (ConfigFile) : compile avec le compilateur natif les primitives de
# lecture/écriture de ConfigFile.cpp, extraites telles quelles des sources, contre un faux LittleFS
# en mémoire, puis vérifie l'aller-retour et la compatibilité avec le format des versions publiées.
# Usage : tests/host/run.sh   (CXX=g++ par défaut ; SRC=<dossier> pour tester d'autres sources de
# ConfigFile, DUMP_SAMPLE=1 pour afficher l'échantillon qu'elles écrivent et régénérer upstream_sample.inc)
set -euo pipefail
HERE=$(cd "$(dirname "$0")" && pwd)
REPO=$(cd "$HERE/../.." && pwd)
CXX=${CXX:-g++}
SRC=${SRC:-$REPO}
OUT=$(mktemp -d)
trap 'rm -rf "$OUT"' EXIT

# Déclarations : des constantes CFG_* jusqu'à la fin de la classe ConfigFile (ShadeConfigFile exclue,
# elle dépend de tout le contrôleur).
awk '/^#define CFG_VALUE_SEP/{p=1} p{print} p&&/^};/&&c{exit} /^class ConfigFile /{c=1}' \
  "$SRC/ConfigFile.h" > "$OUT/configfile_decl.inc"
# Définitions : tailles d'enregistrement et méthodes de ConfigFile, de begin() à readBool().
{
  grep -E '^#define (SHADE_HDR|[A-Z]+_REC_SIZE)' "$SRC/ConfigFile.cpp"
  awk '/^bool ConfigFile::begin/{p=1} p{print} p&&/^}/&&e{exit} /^bool ConfigFile::readBool/{e=1}' \
    "$SRC/ConfigFile.cpp"
} > "$OUT/configfile_impl.inc"
grep -q 'ConfigFile::readBool' "$OUT/configfile_impl.inc" || { echo "Extraction de ConfigFile.cpp impossible"; exit 1; }
grep -q 'class ConfigFile' "$OUT/configfile_decl.inc" || { echo "Extraction de ConfigFile.h impossible"; exit 1; }

"$CXX" -std=c++17 -Wall -Wno-sign-compare -Wno-unused-function -DESPSOMFY_LOG_LEVEL=0 \
  -I"$HERE/shim" -I"$OUT" -I"$REPO" "$HERE/configfile_test.cpp" -o "$OUT/configfile_test"
"$OUT/configfile_test"
