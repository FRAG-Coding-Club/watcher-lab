# Source this to get ESP-IDF v5.5.6 + Espressif QEMU on PATH:
#   source watcher-lab/tools/idf-env.sh
# ESP-IDF's Python deps don't support the system Python 3.15, so this pins 3.11.
export PATH="$(brew --prefix python@3.11)/libexec/bin:$PATH"
export IDF_PATH="$HOME/esp/esp-idf-v5.5"
. "$IDF_PATH/export.sh" > /dev/null 2>&1
