#!/usr/bin/env bash
set -euo pipefail

PKG_NAME="mokz"
ARCH="amd64"
RELEASE_SHA256="${RELEASE_SHA256:-}"

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "${SCRIPT_DIR}/../.." && pwd)"

if [ -z "${VERSION:-}" ]; then
  VERSION="$(sed -nE 's/^project\([^)]*VERSION[[:space:]]+([0-9]+\.[0-9]+\.[0-9]+).*/\1/p' "${REPO_ROOT}/CMakeLists.txt" | head -n1)"
  if [ -z "${VERSION}" ]; then
    echo "エラー: CMakeLists.txt から VERSION を取得できませんでした" >&2
    exit 1
  fi
fi

ARCHIVE_PATH=""
FROM_BUILD=false
BUILD_DIR="${REPO_ROOT}/build"
DATA_DIR=""
OUTPUT_PATH=""

usage() {
  cat <<EOF
Usage: $(basename "$0") [OPTIONS]

Build a Debian/Ubuntu .deb package for ${PKG_NAME} (${VERSION}, ${ARCH}).
Installs libmokz.so into /usr/lib/x86_64-linux-gnu/fcitx5/ and assets into /usr/share/fcitx5/.

Options:
  -a, --archive <path>     Use an existing release tarball (mokz-v${VERSION}-x86_64.tar.gz)
      --sha256 <hex>       Expected SHA-256 checksum for the release tarball
                           (required when auto-downloading; also accepts env RELEASE_SHA256)
      --from-build         Build package from local build artifacts instead of release archive
      --build-dir <dir>    Build directory containing libmokz.so (default: ${BUILD_DIR})
      --data-dir <dir>     Directory containing dict.bin/kenlm.binary/reranker.bin/connection.bin
                           (used with --from-build; default: /usr/share/fcitx5/mokz)
  -o, --output <path>      Output .deb file path (default: ./${PKG_NAME}_${VERSION}_${ARCH}.deb)
      --version <ver>      Override package version (default: ${VERSION})
  -h, --help               Show this help message
EOF
}

while [ $# -gt 0 ]; do
  case "$1" in
    -a|--archive)
      ARCHIVE_PATH="${2:?Missing argument for $1}"
      shift 2
      ;;
    --sha256)
      RELEASE_SHA256="${2:?Missing argument for $1}"
      shift 2
      ;;
    --from-build)
      FROM_BUILD=true
      shift
      ;;
    --build-dir)
      BUILD_DIR="${2:?Missing argument for $1}"
      shift 2
      ;;
    --data-dir)
      DATA_DIR="${2:?Missing argument for $1}"
      shift 2
      ;;
    -o|--output)
      OUTPUT_PATH="${2:?Missing argument for $1}"
      shift 2
      ;;
    --version)
      VERSION="${2:?Missing argument for $1}"
      shift 2
      ;;
    -h|--help)
      usage
      exit 0
      ;;
    *)
      echo "エラー: 不明なオプション: $1" >&2
      usage >&2
      exit 1
      ;;
  esac
done

if ! command -v dpkg-deb >/dev/null 2>&1; then
  echo "エラー: dpkg-deb が見つかりません。dpkg パッケージをインストールしてください。" >&2
  exit 1
fi

if [ -z "$OUTPUT_PATH" ]; then
  OUTPUT_PATH="$(pwd)/${PKG_NAME}_${VERSION}_${ARCH}.deb"
fi

WORK_DIR="$(mktemp -d)"
trap 'rm -rf "$WORK_DIR"' EXIT

reject_symlinks_in_dir() {
  local target_dir="$1"
  if [ -L "$target_dir" ]; then
    echo "エラー: 参照先ディレクトリがシンボリックリンクのため中止しました: ${target_dir}" >&2
    exit 1
  fi
  if [ -d "$target_dir" ] && [ -n "$(find "$target_dir" -type l -print -quit)" ]; then
    echo "エラー: 展開元・参照先ディレクトリ (${target_dir}) にシンボリックリンクが含まれているため中止しました。" >&2
    exit 1
  fi
}

reject_if_symlink() {
  local target_path="$1"
  if [ -L "$target_path" ]; then
    echo "エラー: 参照先ファイルがシンボリックリンクのため中止しました: ${target_path}" >&2
    exit 1
  fi
}

install_icons_explicit() {
  local icons_src="$1"
  local pkg_root="$2"
  reject_symlinks_in_dir "$icons_src"
  if [ ! -d "$icons_src" ]; then
    return 0
  fi
  if [ -f "${icons_src}/mokz-kelp.svg" ]; then
    install -d -m 755 "${pkg_root}/usr/share/icons/hicolor/scalable/apps"
    install -m 644 "${icons_src}/mokz-kelp.svg" \
      "${pkg_root}/usr/share/icons/hicolor/scalable/apps/mokz.svg"
  fi
  for sz in 16 24 32 48 64 128 256; do
    if [ -f "${icons_src}/png/mokz-kelp-${sz}.png" ]; then
      install -d -m 755 "${pkg_root}/usr/share/icons/hicolor/${sz}x${sz}/apps"
      install -m 644 "${icons_src}/png/mokz-kelp-${sz}.png" \
        "${pkg_root}/usr/share/icons/hicolor/${sz}x${sz}/apps/mokz.png"
    fi
  done
  install -d -m 755 "${pkg_root}/usr/share/fcitx5/mokz/icons" "${pkg_root}/usr/share/fcitx5/mokz/icons/png"
  for variant in kelp dark light mono; do
    if [ -f "${icons_src}/mokz-${variant}.svg" ]; then
      install -m 644 "${icons_src}/mokz-${variant}.svg" \
        "${pkg_root}/usr/share/fcitx5/mokz/icons/mokz-${variant}.svg"
    fi
    for sz in 16 24 32 48 64 128 256; do
      if [ -f "${icons_src}/png/mokz-${variant}-${sz}.png" ]; then
        install -m 644 "${icons_src}/png/mokz-${variant}-${sz}.png" \
          "${pkg_root}/usr/share/fcitx5/mokz/icons/png/mokz-${variant}-${sz}.png"
      fi
    done
  done
}

verify_archive_sha256() {
  local file_path="$1"
  local expected="$2"
  if [[ ! "$expected" =~ ^[0-9a-fA-F]{64}$ ]]; then
    echo "エラー: --sha256 / RELEASE_SHA256 は 64 桁の 16 進 SHA-256 値で指定してください。" >&2
    exit 1
  fi
  if ! command -v sha256sum >/dev/null 2>&1; then
    echo "エラー: sha256sum コマンドが見つからないためチェックサム検証を実行できません。" >&2
    exit 1
  fi
  echo "${expected}  ${file_path}" | sha256sum -c -
}

HAS_IBUS_PKG=false

PKG_ROOT="${WORK_DIR}/${PKG_NAME}_${VERSION}_${ARCH}"
install -d -m 755 \
  "${PKG_ROOT}/DEBIAN" \
  "${PKG_ROOT}/usr/lib/x86_64-linux-gnu/fcitx5" \
  "${PKG_ROOT}/usr/share/fcitx5/addon" \
  "${PKG_ROOT}/usr/share/fcitx5/inputmethod" \
  "${PKG_ROOT}/usr/share/fcitx5/mokz" \
  "${PKG_ROOT}/usr/share/doc/${PKG_NAME}"

if [ "$FROM_BUILD" = true ]; then
  SO_FILE="${BUILD_DIR}/libmokz.so"
  reject_if_symlink "$SO_FILE"
  if [ ! -f "$SO_FILE" ]; then
    echo "エラー: ${SO_FILE} が見つかりません。先にビルドを実行してください。" >&2
    exit 1
  fi

  if [ -z "$DATA_DIR" ]; then
    if [ -d "${REPO_ROOT}/data" ]; then
      DATA_DIR="${REPO_ROOT}/data"
    else
      DATA_DIR="/usr/share/fcitx5/mokz"
    fi
  fi
  reject_symlinks_in_dir "$DATA_DIR"

  install -m 755 "$SO_FILE" "${PKG_ROOT}/usr/lib/x86_64-linux-gnu/fcitx5/libmokz.so"
  ADDON_CONF_FILE="${BUILD_DIR}/packaging/conf/addon/mokz.conf"
  reject_if_symlink "$ADDON_CONF_FILE"
  if [ ! -f "$ADDON_CONF_FILE" ]; then
    echo "エラー: ${ADDON_CONF_FILE} が見つかりません。先にビルドを実行してください。" >&2
    exit 1
  fi
  reject_if_symlink "${REPO_ROOT}/packaging/conf/inputmethod/mokz.conf"
  install -m 644 "$ADDON_CONF_FILE" \
    "${PKG_ROOT}/usr/share/fcitx5/addon/mokz.conf"
  install -m 644 "${REPO_ROOT}/packaging/conf/inputmethod/mokz.conf" \
    "${PKG_ROOT}/usr/share/fcitx5/inputmethod/mokz.conf"

  for f in dict.bin kenlm.binary reranker.bin; do
    reject_if_symlink "${DATA_DIR}/${f}"
    if [ ! -f "${DATA_DIR}/${f}" ]; then
      echo "エラー: データファイル ${DATA_DIR}/${f} が見つかりません。" >&2
      exit 1
    fi
    install -m 644 "${DATA_DIR}/${f}" "${PKG_ROOT}/usr/share/fcitx5/mokz/${f}"
  done
  if [ -f "${DATA_DIR}/connection.bin" ]; then
    reject_if_symlink "${DATA_DIR}/connection.bin"
    install -m 644 "${DATA_DIR}/connection.bin" "${PKG_ROOT}/usr/share/fcitx5/mokz/connection.bin"
  fi
  for f in en_dict.bin bio_tagger.bin reranker_v2.bin; do
    if [ -f "${REPO_ROOT}/dict_tools/${f}" ]; then
      reject_if_symlink "${REPO_ROOT}/dict_tools/${f}"
      install -m 644 "${REPO_ROOT}/dict_tools/${f}" "${PKG_ROOT}/usr/share/fcitx5/mokz/${f}"
    elif [ -f "${DATA_DIR}/${f}" ]; then
      reject_if_symlink "${DATA_DIR}/${f}"
      install -m 644 "${DATA_DIR}/${f}" "${PKG_ROOT}/usr/share/fcitx5/mokz/${f}"
    fi
  done

  if [ -x "${BUILD_DIR}/ibus-engine-mokz" ] && [ -f "${BUILD_DIR}/frontends/ibus/mokz.xml" ]; then
    reject_if_symlink "${BUILD_DIR}/ibus-engine-mokz"
    reject_if_symlink "${BUILD_DIR}/frontends/ibus/mokz.xml"
    install -d -m 755 "${PKG_ROOT}/usr/libexec" "${PKG_ROOT}/usr/share/ibus/component"
    install -m 755 "${BUILD_DIR}/ibus-engine-mokz" "${PKG_ROOT}/usr/libexec/ibus-engine-mokz"
    install -m 644 "${BUILD_DIR}/frontends/ibus/mokz.xml" "${PKG_ROOT}/usr/share/ibus/component/mokz.xml"
    HAS_IBUS_PKG=true
  fi

  if [ -x "${BUILD_DIR}/cli/mokz" ]; then
    reject_if_symlink "${BUILD_DIR}/cli/mokz"
    install -d -m 755 "${PKG_ROOT}/usr/bin"
    install -m 755 "${BUILD_DIR}/cli/mokz" "${PKG_ROOT}/usr/bin/mokz"
  fi

  install_icons_explicit "${REPO_ROOT}/assets/icons" "$PKG_ROOT"

  if [ -f "${REPO_ROOT}/LICENSE" ]; then
    reject_if_symlink "${REPO_ROOT}/LICENSE"
    install -m 644 "${REPO_ROOT}/LICENSE" "${PKG_ROOT}/usr/share/doc/${PKG_NAME}/copyright"
  fi
  if [ -f "${REPO_ROOT}/THIRD_PARTY_LICENSES.md" ]; then
    reject_if_symlink "${REPO_ROOT}/THIRD_PARTY_LICENSES.md"
    install -m 644 "${REPO_ROOT}/THIRD_PARTY_LICENSES.md" \
      "${PKG_ROOT}/usr/share/doc/${PKG_NAME}/THIRD_PARTY_LICENSES.md"
  fi
else
  if [ -z "$ARCHIVE_PATH" ]; then
    for candidate in \
      "./mokz-v${VERSION}-x86_64.tar.gz" \
      "${REPO_ROOT}/dist/mokz-v${VERSION}-x86_64.tar.gz"; do
      if [ -f "$candidate" ]; then
        ARCHIVE_PATH="$candidate"
        break
      fi
    done
  fi

  if [ -z "$ARCHIVE_PATH" ]; then
    if [ -z "$RELEASE_SHA256" ]; then
      echo "エラー: リリースアーカイブの自動ダウンロードには SHA-256 チェックサムの明示指定が必須です。" >&2
      echo "       公式 GitHub Release の SHA256SUMS.txt を確認のうえ --sha256 <64桁hex>（または RELEASE_SHA256 環境変数）を指定するか、--archive / --from-build を使用してください。" >&2
      exit 1
    fi
    if [[ ! "$RELEASE_SHA256" =~ ^[0-9a-fA-F]{64}$ ]]; then
      echo "エラー: --sha256 / RELEASE_SHA256 は 64 桁の 16 進 SHA-256 値で指定してください。" >&2
      exit 1
    fi
    if ! command -v sha256sum >/dev/null 2>&1; then
      echo "エラー: sha256sum コマンドが見つからないため自動ダウンロードを中止しました。" >&2
      exit 1
    fi
    if ! command -v curl >/dev/null 2>&1; then
      echo "エラー: curl が見つかりません。--archive でローカルのアーカイブを指定するか curl をインストールしてください。" >&2
      exit 1
    fi
    ARCHIVE_PATH="${WORK_DIR}/mokz-v${VERSION}-x86_64.tar.gz"
    RELEASE_URL="https://github.com/kuwafu/mokz/releases/download/v${VERSION}/mokz-v${VERSION}-x86_64.tar.gz"
    echo "リリースアーカイブを取得しています: ${RELEASE_URL}"
    curl -fsSL -o "$ARCHIVE_PATH" "$RELEASE_URL"
    verify_archive_sha256 "$ARCHIVE_PATH" "$RELEASE_SHA256"
  else
    reject_if_symlink "$ARCHIVE_PATH"
    if [ ! -f "$ARCHIVE_PATH" ]; then
      echo "エラー: アーカイブが見つかりません: ${ARCHIVE_PATH}" >&2
      exit 1
    fi
    if [ -n "$RELEASE_SHA256" ]; then
      verify_archive_sha256 "$ARCHIVE_PATH" "$RELEASE_SHA256"
    fi
  fi

  EXTRACT_DIR="${WORK_DIR}/extract"
  mkdir -p "$EXTRACT_DIR"
  tar -xzf "$ARCHIVE_PATH" -C "$EXTRACT_DIR"
  reject_symlinks_in_dir "$EXTRACT_DIR"

  SRC_DIR="${EXTRACT_DIR}/mokz-v${VERSION}-x86_64"
  if [ ! -d "$SRC_DIR" ]; then
    SRC_DIR="$(find "$EXTRACT_DIR" -mindepth 1 -maxdepth 1 -type d | head -n1)"
  fi

  if [ -z "$SRC_DIR" ] || [ ! -f "${SRC_DIR}/libmokz.so" ]; then
    echo "エラー: アーカイブ内に libmokz.so が見つかりません。" >&2
    exit 1
  fi

  install -m 755 "${SRC_DIR}/libmokz.so" \
    "${PKG_ROOT}/usr/lib/x86_64-linux-gnu/fcitx5/libmokz.so"
  install -m 644 "${SRC_DIR}/conf/addon/mokz.conf" \
    "${PKG_ROOT}/usr/share/fcitx5/addon/mokz.conf"
  install -m 644 "${SRC_DIR}/conf/inputmethod/mokz.conf" \
    "${PKG_ROOT}/usr/share/fcitx5/inputmethod/mokz.conf"
  for f in dict.bin kenlm.binary reranker.bin; do
    if [ ! -f "${SRC_DIR}/data/${f}" ]; then
      echo "エラー: アーカイブ内に必須データファイル data/${f} が見つかりません。" >&2
      exit 1
    fi
    install -m 644 "${SRC_DIR}/data/${f}" "${PKG_ROOT}/usr/share/fcitx5/mokz/${f}"
  done
  for f in connection.bin en_dict.bin bio_tagger.bin reranker_v2.bin; do
    if [ -f "${SRC_DIR}/data/${f}" ]; then
      install -m 644 "${SRC_DIR}/data/${f}" "${PKG_ROOT}/usr/share/fcitx5/mokz/${f}"
    fi
  done

  if [ -f "${SRC_DIR}/ibus/ibus-engine-mokz" ] && [ -f "${SRC_DIR}/ibus/mokz.xml" ]; then
    install -d -m 755 "${PKG_ROOT}/usr/libexec" "${PKG_ROOT}/usr/share/ibus/component"
    install -m 755 "${SRC_DIR}/ibus/ibus-engine-mokz" "${PKG_ROOT}/usr/libexec/ibus-engine-mokz"
    install -m 644 "${SRC_DIR}/ibus/mokz.xml" "${PKG_ROOT}/usr/share/ibus/component/mokz.xml"
    HAS_IBUS_PKG=true
  fi

  if [ -f "${SRC_DIR}/mokz" ]; then
    install -d -m 755 "${PKG_ROOT}/usr/bin"
    install -m 755 "${SRC_DIR}/mokz" "${PKG_ROOT}/usr/bin/mokz"
  fi

  install_icons_explicit "${SRC_DIR}/icons" "$PKG_ROOT"

  [ -f "${SRC_DIR}/LICENSE" ] && install -m 644 "${SRC_DIR}/LICENSE" \
    "${PKG_ROOT}/usr/share/doc/${PKG_NAME}/copyright"
  [ -f "${SRC_DIR}/THIRD_PARTY_LICENSES.md" ] && install -m 644 "${SRC_DIR}/THIRD_PARTY_LICENSES.md" \
    "${PKG_ROOT}/usr/share/doc/${PKG_NAME}/THIRD_PARTY_LICENSES.md"
fi

INSTALLED_SIZE="$(du -sk "${PKG_ROOT}/usr" | awk '{print $1}')"

if [ "$HAS_IBUS_PKG" = true ]; then
  DEB_DEPENDS="fcitx5 | ibus, libc6 (>= 2.33), libstdc++6"
  DEB_SUGGESTS="fcitx5, ibus, libibus-1.0-5"
else
  DEB_DEPENDS="fcitx5, libc6 (>= 2.33), libstdc++6"
  DEB_SUGGESTS="ibus, libibus-1.0-5"
fi

cat > "${PKG_ROOT}/DEBIAN/control" <<EOF
Package: ${PKG_NAME}
Version: ${VERSION}
Section: utils
Priority: optional
Architecture: ${ARCH}
Maintainer: Kuwafu <https://github.com/kuwafu/mokz>
Homepage: https://github.com/kuwafu/mokz
Depends: ${DEB_DEPENDS}
Suggests: ${DEB_SUGGESTS}
Replaces: fcitx5-mokz
Breaks: fcitx5-mokz
Installed-Size: ${INSTALLED_SIZE}
Description: Japanese IME engine for Fcitx5 and IBus
 Mokz is a Japanese input method engine for Fcitx5 and IBus featuring fast
 Viterbi search, parallel English/Japanese lattice conversion, a statically
 linked MARISA-trie dictionary, and an INT8 Bi-CNN + LambdaMART reranker.
EOF
chmod 644 "${PKG_ROOT}/DEBIAN/control"

cat > "${PKG_ROOT}/DEBIAN/postinst" <<'EOF'
#!/bin/sh
set -e
case "$1" in
  configure)
    if command -v mokz >/dev/null 2>&1; then
      echo "Mokz: run 'mokz config' to customize profile (mozc/msime), user_dict, and learning."
    fi
    ;;
esac
exit 0
EOF
chmod 755 "${PKG_ROOT}/DEBIAN/postinst"

if command -v md5sum >/dev/null 2>&1; then
  (cd "${PKG_ROOT}" && find usr -type f -print0 | sort -z | xargs -0 md5sum > DEBIAN/md5sums)
  chmod 644 "${PKG_ROOT}/DEBIAN/md5sums"
fi

mkdir -p "$(dirname "$OUTPUT_PATH")"
if dpkg-deb --help 2>&1 | grep -F -- '--root-owner-group' >/dev/null; then
  dpkg-deb --build --root-owner-group "${PKG_ROOT}" "${OUTPUT_PATH}"
else
  dpkg-deb --build "${PKG_ROOT}" "${OUTPUT_PATH}"
fi

echo "ビルド完了: ${OUTPUT_PATH}"
