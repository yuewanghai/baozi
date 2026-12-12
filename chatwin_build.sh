#!/usr/bin/env bash
# chatwin_build.sh —— 编译 ACP 会话窗（纯 C++，复用 askwin 的 Qt 头与运行库）
set -eu
DIR="$(cd "$(dirname "$0")" && pwd)"
HDRROOT="$DIR/.qt-headers"
SYS=/usr/include/x86_64-linux-gnu/qt6
EXT="$HDRROOT/usr/include/x86_64-linux-gnu/qt6"
MOC="$(find /usr/lib/qt6 /usr/lib/x86_64-linux-gnu/qt6 -name moc -type f 2>/dev/null | head -1)"
LIBS="-l:libQt6WebEngineWidgets.so.6 -l:libQt6WebEngineCore.so.6 -l:libQt6Widgets.so.6 -l:libQt6Gui.so.6 -l:libQt6Network.so.6 -l:libQt6Core.so.6 -lX11"

[ -n "$MOC" ] && {
  "$MOC" "$DIR/chatwin_acp.h" -o "$DIR/moc_chatwin_acp.cpp"
  "$MOC" "$DIR/chatwin_bridge.h" -o "$DIR/moc_chatwin_bridge.cpp"
  "$MOC" "$DIR/chatwin_registry.h" -o "$DIR/moc_chatwin_registry.cpp"
}

g++ -std=c++17 -fPIC -O2 -Wall -Wextra -I"$DIR" \
  -I"$SYS" -I"$SYS/QtCore" -I"$SYS/QtGui" -I"$SYS/QtWidgets" -I"$SYS/QtNetwork" \
  -I"$EXT" -I"$EXT/QtWebEngineWidgets" -I"$EXT/QtWebEngineCore" -I"$EXT/QtWebChannel" \
  -o "$DIR/chatwin" \
  "$DIR/chatwin.cpp" "$DIR/chatwin_preview.cpp" "$DIR/chatwin_acp.cpp" "$DIR/chatwin_bridge.cpp" "$DIR/chatwin_registry.cpp" \
  "$DIR/moc_chatwin_acp.cpp" "$DIR/moc_chatwin_bridge.cpp" "$DIR/moc_chatwin_registry.cpp" \
  $LIBS -l:libQt6WebChannel.so.6

echo "built: chatwin $(stat -c%s "$DIR/chatwin") B"
