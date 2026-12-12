#!/usr/bin/env bash
# package_deb.sh —— 把 baozi + acp-ask-proxy 打成一个最小 DEB
#
#   ./package_deb.sh            构建 baozi_<ver>_amd64.deb
#
# 设计取舍：
#   * 运行时依赖只列 Qt6 与 libx11，其余（icu/nss/gnutls…）由 Qt 包传递带来。
#   * Qt 包名写成「普通名 | t64 名」两种，兼顾 deepin 23 与 Debian 13。
#   * qwebchannel.js 不放 /usr/bin（那一层不该有数据文件），放 /usr/lib/baozi，
#     baozi 里有回退查找。
set -eu

VER="0.9.16"
DIR="$(cd "$(dirname "$0")" && pwd)"
ICONDIR="${ICONDIR:-/tmp/bzicon}"
ROOT="/tmp/bzdeb/baozi"
OUT="$DIR/baozi_${VER}_amd64.deb"

[ -x "$DIR/baozi" ] || { echo "缺少 $DIR/baozi，先跑 baozi_build.sh" >&2; exit 1; }
[ -x "$DIR/proxy-rs/target/release/acp-ask-proxy" ] || { echo "缺少 Rust 代理，先 cargo build --release" >&2; exit 1; }
# 图标缺省从 assets 里的 1024 源图现场生成，省掉手工准备 ICONDIR 的一步
# 优先 ImageMagick，没有就用 ffmpeg（两者参数不同，分别处理）
make_icons() {
    mkdir -p "$ICONDIR"
    if command -v convert >/dev/null 2>&1; then
        for s in 16 24 32 48 64 128 256 512; do
            convert "$DIR/assets/baozi-1024.png" -resize "${s}x${s}" "$ICONDIR/icon_${s}.png"
        done
        return 0
    fi
    if command -v ffmpeg >/dev/null 2>&1; then
        for s in 16 24 32 48 64 128 256 512; do
            ffmpeg -loglevel error -y -i "$DIR/assets/baozi-1024.png" \
                   -vf "scale=${s}:${s}:flags=lanczos" "$ICONDIR/icon_${s}.png" </dev/null
        done
        return 0
    fi
    return 1
}
if [ ! -f "$ICONDIR/icon_512.png" ] && [ -f "$DIR/assets/baozi-1024.png" ]; then
    make_icons || true
fi
for s in 16 24 32 48 64 128 256 512; do
    [ -f "$ICONDIR/icon_${s}.png" ] || { echo "缺少图标 $ICONDIR/icon_${s}.png（装 imagemagick 或 ffmpeg，或手工放好）" >&2; exit 1; }
done

rm -rf "$ROOT"
mkdir -p "$ROOT/DEBIAN" "$ROOT/usr/bin" "$ROOT/usr/lib/baozi" \
         "$ROOT/usr/share/applications" "$ROOT/usr/share/metainfo"

install -m 755 "$DIR/baozi" "$ROOT/usr/bin/baozi"
install -m 755 "$DIR/proxy-rs/target/release/acp-ask-proxy" "$ROOT/usr/bin/acp-ask-proxy"
install -m 644 "$DIR/qwebchannel.js" "$ROOT/usr/lib/baozi/qwebchannel.js"
# 演示 agent：--demo 用的假模型，走真 ACP 协议
install -m 755 "$DIR/tests/demo_agent.py" "$ROOT/usr/lib/baozi/demo_agent.py"
install -m 755 "$DIR/xlsx2html.py" "$ROOT/usr/lib/baozi/xlsx2html.py"
install -m 644 "$DIR/io.github.yuewanghai.baozi.metainfo.xml" \
    "$ROOT/usr/share/metainfo/io.github.yuewanghai.baozi.metainfo.xml"

# 体积优先：这两个二进制都是动态链接，strip 不影响运行
strip --strip-unneeded "$ROOT/usr/bin/baozi" 2>/dev/null || true
strip --strip-unneeded "$ROOT/usr/bin/acp-ask-proxy" 2>/dev/null || true

for s in 16 24 32 48 64 128 256 512; do
    d="$ROOT/usr/share/icons/hicolor/${s}x${s}/apps"
    mkdir -p "$d"
    install -m 644 "$ICONDIR/icon_${s}.png" "$d/baozi.png"
done

cat > "$ROOT/usr/share/applications/baozi.desktop" <<'DESKTOP'
[Desktop Entry]
Type=Application
Name=Baozi
GenericName=Doubao ACP Client
Name[zh_CN]=Baozi 会话窗
Comment=Doubao ACP desktop session client
Comment[zh_CN]=豆包 ACP 本机会话窗
Exec=baozi
Icon=baozi
Terminal=false
Categories=Development;Utility;
StartupWMClass=baozi
Keywords=doubao;acp;chat;session;
DESKTOP
chmod 644 "$ROOT/usr/share/applications/baozi.desktop"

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
Package: baozi
Version: ${VER}
Section: utils
Priority: optional
Architecture: amd64
Depends: libqt6core6 | libqt6core6t64, libqt6gui6 | libqt6gui6t64, libqt6widgets6 | libqt6widgets6t64, libqt6network6 | libqt6network6t64, libqt6webenginewidgets6 | libqt6webenginewidgets6t64, libqt6webenginecore6 | libqt6webenginecore6t64, libqt6webchannel6 | libqt6webchannel6t64, libx11-6
Suggests: nodejs, python3
Installed-Size: ${SIZE}
Homepage: https://github.com/yuewanghai/baozi
Maintainer: yuewanghai <yuewanghai@users.noreply.github.com>
Description: Baozi - ACP desktop session client
 A Qt6/WebEngine desktop front-end for the Doubao CLI ACP server.
 Bundles acp-ask-proxy, a Rust man-in-the-middle that turns
 session/request_permission into local desktop dialogs instead of
 remote web prompts.
 .
 Requires the Doubao CLI (doubao) to be installed and logged in on the
 same machine. Run "baozi --doctor" to check the environment.
 Run "baozi --demo" to try the interface with a bundled demo agent
 (real ACP, no account needed).
CONTROL

chmod 644 "$ROOT/DEBIAN/control"
[ -f "$ROOT/DEBIAN/md5sums" ] && rm -f "$ROOT/DEBIAN/md5sums"

dpkg-deb --root-owner-group --build "$ROOT" "$OUT" >/dev/null
echo "built: $OUT"
ls -lh "$OUT" | awk '{print $5, $9}'
dpkg-deb -I "$OUT" | sed -n '1,20p'