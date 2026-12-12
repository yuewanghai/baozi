#!/usr/bin/env bash
# baozi_build.sh —— 编译 ACP 会话窗（纯 C++，复用 askwin 的 Qt 头与运行库）
set -eu
DIR="$(cd "$(dirname "$0")" && pwd)"
HDRROOT="$DIR/.qt-headers"
SYS=/usr/include/x86_64-linux-gnu/qt6
EXT="$HDRROOT/usr/include/x86_64-linux-gnu/qt6"
MOC="$(find /usr/lib/qt6 /usr/lib/x86_64-linux-gnu/qt6 -name moc -type f 2>/dev/null | head -1)"
LIBS="-l:libQt6WebEngineWidgets.so.6 -l:libQt6WebEngineCore.so.6 -l:libQt6Widgets.so.6 -l:libQt6Gui.so.6 -l:libQt6Network.so.6 -l:libQt6Core.so.6 -lX11"

[ -n "$MOC" ] && {
  "$MOC" "$DIR/baozi_acp.h" -o "$DIR/moc_baozi_acp.cpp"
  "$MOC" "$DIR/baozi_bridge.h" -o "$DIR/moc_baozi_bridge.cpp"
  "$MOC" "$DIR/baozi_registry.h" -o "$DIR/moc_baozi_registry.cpp"
  "$MOC" "$DIR/baozi_ask.h" -o "$DIR/moc_baozi_ask.cpp"
}

g++ -std=c++17 -fPIC -O2 -Wall -Wextra -I"$DIR" \
  -I"$SYS" -I"$SYS/QtCore" -I"$SYS/QtGui" -I"$SYS/QtWidgets" -I"$SYS/QtNetwork" \
  -I"$EXT" -I"$EXT/QtWebEngineWidgets" -I"$EXT/QtWebEngineCore" -I"$EXT/QtWebChannel" \
  -o "$DIR/baozi" \
  -DBAOZI_VERSION=\"0.9.21\" \
  "$DIR/baozi.cpp" "$DIR/baozi_preview.cpp" "$DIR/baozi_acp.cpp" "$DIR/baozi_bridge.cpp" "$DIR/baozi_registry.cpp" "$DIR/baozi_ask.cpp" \
  "$DIR/moc_baozi_acp.cpp" "$DIR/moc_baozi_bridge.cpp" "$DIR/moc_baozi_registry.cpp" "$DIR/moc_baozi_ask.cpp" \
  $LIBS -l:libQt6WebChannel.so.6

echo "built: baozi $(stat -c%s "$DIR/baozi") B"
