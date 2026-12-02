#!/system/bin/sh
# Instalador (KernelSU / SukiSU / APatch / Magisk)
SKIPUNZIP=0

ui_print "- GPU Spoof (CODM)"
if [ "$ARCH" != "arm64" ] && [ "$KSU_ARCH" != "arm64" ]; then
  abort "! Somente arm64-v8a"
fi
if [ ! -f "$MODPATH/zygisk/arm64-v8a.so" ]; then
  abort "! zygisk/arm64-v8a.so nao encontrado no zip"
fi
set_perm_recursive "$MODPATH" 0 0 0755 0644
ui_print "- Edite /data/adb/modules/gpuspoof/config.txt para trocar GPU/apps"
ui_print "- Reinicie o aparelho uma vez para o Zygisk carregar o modulo"
