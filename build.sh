#!/bin/bash
# Компиляция C-движка в WebAssembly
# Требование: emscripten (brew install emscripten)
#
# Проверка установки:
#   emcc --version
#
# Запуск:
#   chmod +x build.sh && ./build.sh

set -e

echo "=== Сборка Hexxagon WASM Engine ==="

emcc hexxagon_engine.c \
  -O3 \
  -o hexxagon_engine.js \
  -s WASM=1 \
  -s MODULARIZE=1 \
  -s EXPORT_NAME='HexxagonEngine' \
  -s EXPORTED_FUNCTIONS='["_wasm_init","_wasm_get_move","_wasm_get_score","_wasm_get_nodes","_wasm_get_depth","_wasm_get_elapsed","_malloc","_free"]' \
  -s EXPORTED_RUNTIME_METHODS='["HEAP8"]' \
  -s ALLOW_MEMORY_GROWTH=1 \
  -s TOTAL_MEMORY=67108864 \
  -lm

echo "=== Готово: hexxagon_engine.js + hexxagon_engine.wasm ==="
echo "Откройте arena.html — WASM Bot и WASM Strong появятся автоматически"
