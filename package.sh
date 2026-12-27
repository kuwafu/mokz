#!/usr/bin/env bash
set -euo pipefail

if [ -z "${VERSION:-}" ]; then
  VERSION="$(sed -nE 's/^project\([^)]*VERSION[[:space:]]+([0-9]+\.[0-9]+\.[0-9]+).*/\1/p' CMakeLists.txt | head -n1)"
  if [ -z "${VERSION}" ]; then
    echo "エラー: CMakeLists.txt から VERSION を取得できませんでした" >&2
    exit 1
  fi
fi
DATA_DIR="${DATA_DIR:-/usr/share/fcitx5/mokz}"
BIN_NAME="mokz-v${VERSION}-x86_64"
SRC_NAME="mokz-v${VERSION}-source"
BIN_DIR="dist/${BIN_NAME}"
SRC_DIR="dist/${SRC_NAME}"

echo "=== 1. クリーンビルド (v${VERSION}) ==="
rm -rf build dist
cmake -B build \
  -DCMAKE_BUILD_TYPE=Release \
  -DCMAKE_INSTALL_PREFIX=/usr \
  -DMOKZ_BUILD_FCITX5=ON \
  -DMOKZ_BUILD_IBUS=AUTO
cmake --build build -j"$(nproc)"
ctest --test-dir build --output-on-failure

echo "=== 2. バイナリ検証（依存ライブラリ & ハードコードパス） ==="
ldd build/libmokz.so
if ldd build/libmokz.so | grep -F "not found" >/dev/null; then
  echo "エラー: libmokz.so に未解決の共有ライブラリ依存があります" >&2
  exit 1
fi
if ldd build/libmokz.so | grep -F "libmarisa" >/dev/null; then
  echo "エラー: libmokz.so で libmarisa が動的リンクのままです" >&2
  exit 1
fi
if strings build/libmokz.so | grep -E "/home/|/workspace/" >/dev/null; then
  echo "エラー: libmokz.so 内にローカル開発パスが残存しています" >&2
  exit 1
fi

HAS_IBUS=false
if [ -x build/ibus-engine-mokz ] && [ -f build/frontends/ibus/mokz.xml ]; then
  HAS_IBUS=true
  ldd build/ibus-engine-mokz
  if ldd build/ibus-engine-mokz | grep -F "not found" >/dev/null; then
    echo "エラー: ibus-engine-mokz に未解決の共有ライブラリ依存があります" >&2
    exit 1
  fi
  if ldd build/ibus-engine-mokz | grep -F "libmarisa" >/dev/null; then
    echo "エラー: ibus-engine-mokz で libmarisa が動的リンクのままです" >&2
    exit 1
  fi
  if strings build/ibus-engine-mokz | grep -E "/home/|/workspace/" >/dev/null; then
    echo "エラー: ibus-engine-mokz 内にローカル開発パスが残存しています" >&2
    exit 1
  fi
  ./build/ibus-engine-mokz --xml | grep -F "<layout>default</layout>" >/dev/null
fi

HAS_CLI=false
if [ -x build/cli/mokz ]; then
  HAS_CLI=true
  ldd build/cli/mokz
  if ldd build/cli/mokz | grep -F "not found" >/dev/null; then
    echo "エラー: mokz に未解決の共有ライブラリ依存があります" >&2
    exit 1
  fi
  if strings build/cli/mokz | grep -E "/home/|/workspace/" >/dev/null; then
    echo "エラー: mokz 内にローカル開発パスが残存しています" >&2
    exit 1
  fi
fi

copy_model_assets() {
  local dest_dir="$1"
  mkdir -p "${dest_dir}"

  # 必須ベースモデル (dict.bin, kenlm.binary, reranker.bin)
  for f in dict.bin kenlm.binary reranker.bin; do
    if [ ! -f "${DATA_DIR}/${f}" ]; then
      echo "エラー: 必須データファイル ${DATA_DIR}/${f} が見つかりません" >&2
      exit 1
    fi
    cp -L "${DATA_DIR}/${f}" "${dest_dir}/${f}"
  done
  if [ -f "${DATA_DIR}/connection.bin" ]; then
    cp -L "${DATA_DIR}/connection.bin" "${dest_dir}/connection.bin"
  fi

  # 第2〜6段 新設 v2 アセット (dict_tools/ を正とし、不在時のみ DATA_DIR フォールバック)
  for f in en_dict.bin bio_tagger.bin reranker_v2.bin; do
    if [ -f "dict_tools/${f}" ]; then
      cp -L "dict_tools/${f}" "${dest_dir}/${f}"
    elif [ -f "${DATA_DIR}/${f}" ]; then
      cp -L "${DATA_DIR}/${f}" "${dest_dir}/${f}"
    else
      echo "エラー: 必須 v2 アセット ${f} が dict_tools/ または ${DATA_DIR}/ に見つかりません" >&2
      exit 1
    fi
  done
}

echo "=== 3. バイナリ配布アーカイブ構成 (${BIN_NAME}.tar.gz) ==="
mkdir -p "${BIN_DIR}/conf" "${BIN_DIR}/data"
cp build/libmokz.so "${BIN_DIR}/"
strip --strip-unneeded "${BIN_DIR}/libmokz.so"
cp -r packaging/conf/* "${BIN_DIR}/conf/"
rm -f "${BIN_DIR}/conf/addon/mokz.conf.in"
cp build/packaging/conf/addon/mokz.conf "${BIN_DIR}/conf/addon/mokz.conf"
cp packaging/install.sh packaging/uninstall.sh packaging/README.md "${BIN_DIR}/"
[ -f LICENSE ] && cp LICENSE "${BIN_DIR}/"
[ -f THIRD_PARTY_LICENSES.md ] && cp THIRD_PARTY_LICENSES.md "${BIN_DIR}/"

if [ "${HAS_IBUS}" = true ]; then
  mkdir -p "${BIN_DIR}/ibus"
  cp build/ibus-engine-mokz "${BIN_DIR}/ibus/ibus-engine-mokz"
  strip --strip-unneeded "${BIN_DIR}/ibus/ibus-engine-mokz"
  cp build/frontends/ibus/mokz.xml "${BIN_DIR}/ibus/mokz.xml"
fi

if [ "${HAS_CLI}" = true ]; then
  cp build/cli/mokz "${BIN_DIR}/mokz"
  strip --strip-unneeded "${BIN_DIR}/mokz"
fi

if [ -d assets/icons ]; then
  mkdir -p "${BIN_DIR}/icons"
  cp -r assets/icons/* "${BIN_DIR}/icons/"
fi

copy_model_assets "${BIN_DIR}/data"
tar -czf "dist/${BIN_NAME}.tar.gz" -C dist "${BIN_NAME}"

echo "=== 4. ソースコード配布アーカイブ構成 (${SRC_NAME}.tar.gz) ==="
mkdir -p "${SRC_DIR}/packaging/conf" "${SRC_DIR}/data"
cp CMakeLists.txt CMakePresets.json "${SRC_DIR}/"
cp -r cli "${SRC_DIR}/"
cp -r core "${SRC_DIR}/"
cp -r frontends "${SRC_DIR}/"
if [ -d assets ]; then
  cp -r assets "${SRC_DIR}/"
fi
cp -r tests "${SRC_DIR}/"
cp -r third_party "${SRC_DIR}/"
cp -r packaging/conf/* "${SRC_DIR}/packaging/conf/"
cp packaging/build_and_install.sh "${SRC_DIR}/"
cp packaging/uninstall.sh "${SRC_DIR}/"
cp packaging/README_SRC.md "${SRC_DIR}/README.md"
[ -f LICENSE ] && cp LICENSE "${SRC_DIR}/"
[ -f THIRD_PARTY_LICENSES.md ] && cp THIRD_PARTY_LICENSES.md "${SRC_DIR}/"

if [ -d dict_tools ]; then
  mkdir -p "${SRC_DIR}/dict_tools"
  find dict_tools -maxdepth 1 -type f \( -name "*.py" -o -name "*.sh" -o -name "*.cpp" -o -name "*.hpp" -o -name "*.md" -o -name "*.bin" \) -exec cp {} "${SRC_DIR}/dict_tools/" \;
fi

copy_model_assets "${SRC_DIR}/data"
tar -czf "dist/${SRC_NAME}.tar.gz" -C dist "${SRC_NAME}"

echo "=== 完了: dist/ 配下にバイナリ版・ソース版の両方を生成しました ==="
ls -lh dist/*.tar.gz
