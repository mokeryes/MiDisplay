#!/bin/zsh
# MiDisplay 免费代码签名配置工具（$0 方案）
# 用法：
#   ./scripts/setup-signing.sh local-cert   # 创建 10 年有效期本机自签名代码签名证书 "MiDisplay Dev"
#   ./scripts/setup-signing.sh export-ci    # 导出本机 Apple Development / Developer ID 证书为 CI Secrets 指引
set -euo pipefail

CERT_NAME="${CERT_NAME:-MiDisplay Dev}"
LOGIN_KEYCHAIN="$HOME/Library/Keychains/login.keychain-db"

usage() {
  cat <<'EOF'
MiDisplay 免费代码签名配置工具（零付费解决更新后重授权问题）

用法:
  ./scripts/setup-signing.sh local-cert
      在本机登录钥匙串创建 10 年期自签名代码签名证书「MiDisplay Dev」并设为代码签名信任。
      适合本机 ./build.sh / ./install.sh 长期零维护使用。

  ./scripts/setup-signing.sh export-ci
      导出本机已有的有效 Apple Development（或 Developer ID Application）证书为加密 .p12，
      输出可直接执行的 gh secret set 命令，供 GitHub Actions 发布包免费获得跨版本稳定签名。
EOF
}

cmd_local_cert() {
  if security find-identity -v -p codesigning "$LOGIN_KEYCHAIN" 2>/dev/null | grep -Fq "\"${CERT_NAME}\""; then
    echo "✅ 钥匙串中已存在有效的代码签名证书「${CERT_NAME}」，无需重复创建。"
    security find-identity -v -p codesigning "$LOGIN_KEYCHAIN" | grep -F "\"${CERT_NAME}\"" || true
    exit 0
  fi

  local tmpdir
  tmpdir="$(mktemp -d "${TMPDIR:-/tmp}/midisplay-cert.XXXXXX")"
  trap 'rm -rf "$tmpdir"' EXIT

  local conf="$tmpdir/cert.cnf"
  local key="$tmpdir/key.pem"
  local crt="$tmpdir/crt.pem"
  local p12="$tmpdir/cert.p12"
  local p12_pass
  p12_pass="$(openssl rand -hex 16)"

  cat > "$conf" <<EOF
[ req ]
default_bits       = 2048
distinguished_name = dn
x509_extensions    = codesign_ext
prompt             = no

[ dn ]
CN = ${CERT_NAME}
O  = MiDisplay Local

[ codesign_ext ]
basicConstraints = critical, CA:false
keyUsage         = critical, digitalSignature
extendedKeyUsage = critical, codeSigning
EOF

  echo "🔐 正在生成 10 年期自签名代码签名证书「${CERT_NAME}」…"
  openssl req -x509 -newkey rsa:2048 -nodes -sha256 -days 3650 \
    -config "$conf" -keyout "$key" -out "$crt" >/dev/null 2>&1

  # macOS security import 需要兼容旧 PKCS#12 加密算法（-legacy 在 OpenSSL 3 可用，LibreSSL 自动回退）
  if openssl pkcs12 -help 2>&1 | grep -q -- '-legacy'; then
    openssl pkcs12 -export -legacy -out "$p12" -inkey "$key" -in "$crt" -passout "pass:${p12_pass}"
  else
    openssl pkcs12 -export -out "$p12" -inkey "$key" -in "$crt" -passout "pass:${p12_pass}"
  fi

  echo "🔑 正在导入登录钥匙串并授权 codesign 访问…"
  security import "$p12" -k "$LOGIN_KEYCHAIN" -P "$p12_pass" -T /usr/bin/codesign -T /usr/bin/security >/dev/null

  echo "🛡️ 正在设置本机代码签名信任（系统可能会弹出一次密码确认框）…"
  security add-trusted-cert -r trustRoot -p codeSign -k "$LOGIN_KEYCHAIN" "$crt"

  echo ""
  echo "✅ 证书「${CERT_NAME}」已就绪："
  security find-identity -v -p codesigning "$LOGIN_KEYCHAIN" | grep -F "\"${CERT_NAME}\"" || true
  echo ""
  echo "下一步：运行 ./install.sh 安装新版本，在「系统设置 → 隐私与安全性 → 设备控制和数据访问」完成最后一次授权后，后续所有本机更新均无需再重新授权。"
}

cmd_export_ci() {
  local picked=""
  picked="$(security find-identity -v -p codesigning 2>/dev/null | python3 -c '
import re, sys
candidates = []
for line in sys.stdin:
    if "CSSMERR_" in line:
        continue
    m = re.match(r"^\s*\d+\)\s+([0-9A-Fa-f]{40})\s+\"([^\"]+)\"", line)
    if not m:
        continue
    sha1, name = m.group(1).upper(), m.group(2)
    if name.startswith("Developer ID Application:"):
        candidates.append((0, sha1, name))
    elif name.startswith("Apple Development:"):
        candidates.append((1, sha1, name))
candidates.sort()
if candidates:
    _, sha1, name = candidates[0]
    print(f"{sha1}|{name}")
')"

  if [[ -z "$picked" ]]; then
    echo "❌ 未在本机钥匙串找到有效的 Apple Development 或 Developer ID Application 证书。" >&2
    echo "   若仅需本机免重授权，请运行：./scripts/setup-signing.sh local-cert" >&2
    echo "   若需同时覆盖 GitHub Release：请在 Xcode → Settings → Accounts 中免费登录 Apple ID 并生成一张 Apple Development 证书后再运行本命令。" >&2
    exit 1
  fi

  local sha1="${picked%%|*}"
  local name="${picked#*|}"
  echo "🔎 已选中有效证书：${name} (${sha1})"

  local out_dir
  out_dir="$(mktemp -d "${TMPDIR:-/tmp}/midisplay-ci-export.XXXXXX")"
  local p12_path="$out_dir/macos-sign.p12"
  local b64_path="$out_dir/macos-sign.p12.b64"
  local p12_pass
  p12_pass="$(openssl rand -base64 24 | tr -d '\r\n')"

  echo "📦 正在从登录钥匙串导出加密 .p12（若系统弹钥匙串授权框，请点击「允许」）…"
  echo "   注意：若导出包含多张证书，请确认系统仅导出目标私钥；如遇钥匙串拒绝非交互导出，也可在「钥匙串访问」App 中右键该证书手动导出 .p12。"

  if ! security export -k "$LOGIN_KEYCHAIN" -t identities -f pkcs12 -P "$p12_pass" -o "$p12_path" 2>/dev/null; then
    echo "⚠️ 命令行直接导出失败（可能是钥匙串 ACL 限制），请改用「钥匙串访问」手动导出该证书为 .p12，然后执行：" >&2
    echo "   base64 -i <你的.p12路径> | gh secret set MACOS_SIGN_P12_BASE64" >&2
    echo "   printf '%s' '<你的导出密码>' | gh secret set MACOS_SIGN_P12_PASSWORD" >&2
    echo "   printf '%s' '${name}' | gh secret set MACOS_SIGN_IDENTITY" >&2
    rm -rf "$out_dir"
    exit 1
  fi

  base64 -i "$p12_path" | tr -d '\r\n' > "$b64_path"

  cat <<EOF

✅ 导出成功（临时目录：${out_dir}，用完请立即删除）！

请执行以下 3 条命令把免费稳定签名配置到 GitHub Actions Secrets：

  gh secret set MACOS_SIGN_P12_BASE64 < "${b64_path}"
  printf '%s' '${p12_pass}' | gh secret set MACOS_SIGN_P12_PASSWORD
  printf '%s' '${name}' | gh secret set MACOS_SIGN_IDENTITY

配置完成后请立即清理临时导出文件：
  rm -rf "${out_dir}"
EOF
}

case "${1:-}" in
  local-cert) cmd_local_cert ;;
  export-ci)  cmd_export_ci ;;
  *)          usage; exit 1 ;;
esac
