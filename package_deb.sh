#!/usr/bin/env bash
# package_deb.sh —— 把 chatwin + acp-ask-proxy 打成一个最小 DEB
#
#   ./package_deb.sh            构建 chatwin_<ver>_amd64.deb
#
# 设计取舍：
#   * 运行时依赖只列 Qt6 与 libx11，其余（icu/nss/gnutls…）由 Qt 包传递带来。
#   * Qt 包名写成「普通名 | t64 名」两种，兼顾 deepin 23 与 Debian 13。
#   * qwebchannel.js 不放 /usr/bin（那一层不该有数据文件），放 /usr/lib/chatwin，
#     chatwin 里有回退查找。
set -eu

VER="0.9.15"
DIR="$(cd "$(dirname "$0")" && pwd)"
ICONDIR="${ICONDIR:-/tmp/cwicon}"
ROOT="/tmp/cwdeb/chatwin"
OUT="$DIR/chatwin_${VER}_amd64.deb"

[ -x "$DIR/chatwin" ] || { echo "缺少 $DIR/chatwin，先跑 chatwin_build.sh" >&2; exit 1; }
[ -x "$DIR/proxy-rs/target/release/acp-ask-proxy" ] || { echo "缺少 Rust 代理，先 cargo build --release" >&2; exit 1; }
for s in 16 24 32 48 64 128 256 512; do
    [ -f "$ICONDIR/icon_${s}.png" ] || { echo "缺少图标 $ICONDIR/icon_${s}.png" >&2; exit 1; }
done

rm -rf "$ROOT"
mkdir -p "$ROOT/DEBIAN" "$ROOT/usr/bin" "$ROOT/usr/lib/chatwin" "$ROOT/usr/share/applications"

install -m 755 "$DIR/chatwin" "$ROOT/usr/bin/chatwin"
install -m 755 "$DIR/proxy-rs/target/release/acp-ask-proxy" "$ROOT/usr/bin/acp-ask-proxy"
install -m 644 "$DIR/qwebchannel.js" "$ROOT/usr/lib/chatwin/qwebchannel.js"

# 体积优先：这两个二进制都是动态链接，strip 不影响运行
strip --strip-unneeded "$ROOT/usr/bin/chatwin" 2>/dev/null || true
strip --strip-unneeded "$ROOT/usr/bin/acp-ask-proxy" 2>/dev/null || true

for s in 16 24 32 48 64 128 256 512; do
    d="$ROOT/usr/share/icons/hicolor/${s}x${s}/apps"
    mkdir -p "$d"
    install -m 644 "$ICONDIR/icon_${s}.png" "$d/chatwin.png"
done

cat > "$ROOT/usr/share/applications/chatwin.desktop" <<'DESKTOP'
[Desktop Entry]
Type=Application
Name=Baozi
GenericName=Doubao ACP Client
Name[zh_CN]=Baozi 会话窗
Comment=Doubao ACP desktop session client
Comment[zh_CN]=豆包 ACP 本机会话窗
Exec=chatwin
Icon=chatwin
Terminal=false
Categories=Development;Utility;
StartupWMClass=chatwin
Keywords=doubao;acp;chat;session;
DESKTOP
chmod 644 "$ROOT/usr/share/applications/chatwin.desktop"

cat > "$ROOT/DEBIAN/postinst" <<'POSTINST'
#!/bin/sh
set -e
if command -v gtk-update-icon-cache >/dev/null 2>&1; then
  gtk-update-icon-cache -q -t -f /usr/share/icons/hicolor 2>/dev/null || true
fi
exit 0
POSTINST
chmod 755 "$ROOT/DEBIAN/postinst"

SIZE="$(du -sk --exclude=DEBIAN "$ROOT" | cut -f1)"

cat > "$ROOT/DEBIAN/control" <<CONTROL
Package: chatwin
Version: ${VER}
Section: utils
Priority: optional
Architecture: amd64
Depends: libqt6core6 | libqt6core6t64, libqt6gui6 | libqt6gui6t64, libqt6widgets6 | libqt6widgets6t64, libqt6network6 | libqt6network6t64, libqt6webenginewidgets6 | libqt6webenginewidgets6t64, libqt6webenginecore6 | libqt6webenginecore6t64, libqt6webchannel6 | libqt6webchannel6t64, libx11-6
Suggests: nodejs
Installed-Size: ${SIZE}
Maintainer: yuewanghai <yuewanghai@local>
Description: ChatWin - ACP desktop session client
 A Qt6/WebEngine desktop front-end for the Doubao CLI ACP server.
 Bundles acp-ask-proxy, a Rust man-in-the-middle that turns
 session/request_permission into local desktop dialogs instead of
 remote web prompts.
 .
 Requires the Doubao CLI (doubao) to be installed and logged in on the
 same machine. Run "chatwin --doctor" to check the environment.
CONTROL

chmod 644 "$ROOT/DEBIAN/control"
[ -f "$ROOT/DEBIAN/md5sums" ] && rm -f "$ROOT/DEBIAN/md5sums"

dpkg-deb --root-owner-group --build "$ROOT" "$OUT" >/dev/null
echo "built: $OUT"
ls -lh "$OUT" | awk '{print $5, $9}'
dpkg-deb -I "$OUT" | sed -n '1,20p'