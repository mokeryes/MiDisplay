#!/usr/bin/env bash
# 清理旧版 GitHub Release，仅保留目标最新版本（只删除 Release 对象，完整保留所有 Git Tag）。
#
# 设计要点：
#   1. 默认开启 --require-complete：仅在目标 Release（vX.Y.Z）为正式版且同时齐备
#      macOS (.pkg/.zip/SHA256)、Windows (Setup.exe/.zip/SHA256) 与 BLE APK (.apk/SHA256)
#      全量 8 项资产时才执行清理；若另一端尚未合流则安全跳过并退出 0。
#   2. 防降级保护：若仓库中存在更高版本号的正式 Release（如重跑旧 Tag），拒绝清理以免误删最新版。
#   3. 幂等与并发安全：本地 macOS 脚本与云端 Windows/macOS 工作流均可调用，已删或 404 自动跳过。
#   4. 绝不删除 Git Tag：通过 DELETE /repos/{owner}/{repo}/releases/{release_id} 仅删除 Release。

set -euo pipefail

REPO=""
REQUIRE_COMPLETE=1
FORCE=0
DRY_RUN=0
KEEP_TAG=""

usage() {
  cat <<'EOF'
用法: ./scripts/prune-old-releases.sh [选项] [vX.Y.Z]

仅保留目标版本 GitHub Release，删除其余旧版已发布 Release（保留全部 Git Tag）。
若省略版本号，默认读取根目录 VERSION.txt 生成 vX.Y.Z。

选项:
  --repo OWNER/REPO     指定 GitHub 仓库（默认自动检测 GITHUB_REPO / GITHUB_REPOSITORY / origin）
  --require-complete    要求目标 Release 已齐备双端 + APK 全量 8 项资产才清理（默认开启）
  --force               跳过双端资产齐备性与更高版本保护，强制仅保留目标 Release
  --dry-run             仅预览待保留与待删除的 Release，不执行删除
  -h, --help            显示本帮助信息
EOF
}

while [[ $# -gt 0 ]]; do
  case "$1" in
    --repo)
      if [[ $# -lt 2 ]]; then
        echo "❌ --repo 缺少参数值" >&2
        exit 1
      fi
      REPO="$2"
      shift 2
      ;;
    --require-complete)
      REQUIRE_COMPLETE=1
      shift
      ;;
    --force)
      FORCE=1
      REQUIRE_COMPLETE=0
      shift
      ;;
    --dry-run)
      DRY_RUN=1
      shift
      ;;
    -h|--help)
      usage
      exit 0
      ;;
    -*)
      echo "❌ 未知参数: $1" >&2
      usage >&2
      exit 1
      ;;
    *)
      if [[ -n "$KEEP_TAG" ]]; then
        echo "❌ 仅支持指定一个待保留的 Release Tag（多余参数: $1）" >&2
        exit 1
      fi
      KEEP_TAG="$1"
      shift
      ;;
  esac
done

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
ROOT_DIR="$(cd "$SCRIPT_DIR/.." && pwd)"

if [[ -z "$KEEP_TAG" ]]; then
  if [[ -f "$ROOT_DIR/VERSION.txt" ]]; then
    KEEP_TAG="v$(tr -d '\r\n' < "$ROOT_DIR/VERSION.txt")"
  else
    echo "❌ 未指定待保留的 Release Tag，且未找到 VERSION.txt。" >&2
    usage >&2
    exit 1
  fi
fi

if ! command -v gh >/dev/null 2>&1; then
  echo "❌ 未找到 GitHub CLI (gh)，无法清理旧版 Release。" >&2
  exit 1
fi

detect_repo() {
  if [[ -n "$REPO" ]]; then
    printf '%s\n' "$REPO"
    return 0
  fi
  if [[ -n "${GITHUB_REPO:-}" ]]; then
    printf '%s\n' "$GITHUB_REPO"
    return 0
  fi
  if [[ -n "${GITHUB_REPOSITORY:-}" ]]; then
    printf '%s\n' "$GITHUB_REPOSITORY"
    return 0
  fi
  local origin_url re
  origin_url="$(git -C "$ROOT_DIR" remote get-url origin 2>/dev/null || true)"
  re='github\.com[:/]([^/]+/[^/.]+)(\.git)?$'
  if [[ "$origin_url" =~ $re ]]; then
    printf '%s\n' "${BASH_REMATCH[1]}"
    return 0
  fi
  echo "❌ 无法解析 GitHub 仓库名，请通过 --repo owner/repo 或 GITHUB_REPO 指定。" >&2
  return 1
}

extract_semver() {
  local tag="$1"
  local stripped="${tag#macos-}"
  stripped="${stripped#windows-}"
  stripped="${stripped#v}"
  local re='^[0-9]+\.[0-9]+\.[0-9]+$'
  if [[ "$stripped" =~ $re ]]; then
    printf '%s\n' "$stripped"
    return 0
  fi
  return 1
}

# 若 SemVer $1 > $2 返回 0，否则返回 1
semver_gt() {
  local a_maj a_min a_pat b_maj b_min b_pat
  IFS=. read -r a_maj a_min a_pat <<< "$1"
  IFS=. read -r b_maj b_min b_pat <<< "$2"
  if (( 10#$a_maj != 10#$b_maj )); then
    (( 10#$a_maj > 10#$b_maj ))
    return
  fi
  if (( 10#$a_min != 10#$b_min )); then
    (( 10#$a_min > 10#$b_min ))
    return
  fi
  (( 10#$a_pat > 10#$b_pat ))
}

REPO="$(detect_repo)"

# 非 --force 模式下，仅对统一双端正式标签 vX.Y.Z 执行自动清理
UNIFIED_TAG_RE='^v[0-9]+\.[0-9]+\.[0-9]+$'
if [[ "$FORCE" != "1" && ! "$KEEP_TAG" =~ $UNIFIED_TAG_RE ]]; then
  echo "ℹ️  ${KEEP_TAG} 不是统一正式版标签 (vX.Y.Z)，跳过自动清理旧版 Release。"
  exit 0
fi

KEEP_VER="${KEEP_TAG#v}"

# 查询目标 Release 元数据与资产列表（单次 API 请求，不依赖外部 jq）
if ! META_LINES="$(gh api "repos/${REPO}/releases/tags/${KEEP_TAG}" \
  --jq '"ID=\(.id)", "DRAFT=\(.draft)", "PRERELEASE=\(.prerelease)", ((.assets // [])[] | "ASSET=\(.name)")' 2>/dev/null)"; then
  echo "❌ 未在仓库 ${REPO} 找到目标 Release: ${KEEP_TAG}，取消清理以保护现有版本。" >&2
  exit 1
fi

KEEP_ID="$(sed -n 's/^ID=//p' <<< "$META_LINES" | head -n 1)"
IS_DRAFT="$(sed -n 's/^DRAFT=//p' <<< "$META_LINES" | head -n 1)"
IS_PRERELEASE="$(sed -n 's/^PRERELEASE=//p' <<< "$META_LINES" | head -n 1)"

if [[ -z "$KEEP_ID" ]]; then
  echo "❌ 无法解析目标 Release ${KEEP_TAG} 的 ID，取消清理。" >&2
  exit 1
fi

if [[ "$FORCE" != "1" ]]; then
  if [[ "$IS_DRAFT" == "true" || "$IS_PRERELEASE" == "true" ]]; then
    echo "ℹ️  Release ${KEEP_TAG} 为草稿或预发布版本 (draft=${IS_DRAFT}, prerelease=${IS_PRERELEASE})，跳过旧版清理。"
    exit 0
  fi
fi

if [[ "$REQUIRE_COMPLETE" == "1" ]]; then
  REQUIRED_ASSETS=(
    "MiDisplay-${KEEP_VER}-macOS.zip"
    "MiDisplay-${KEEP_VER}-macOS.pkg"
    "MiDisplay-${KEEP_VER}-macOS-SHA256SUMS.txt"
    "MiDisplay-${KEEP_VER}-Windows-x64-Setup.exe"
    "MiDisplay-${KEEP_VER}-Windows-x64.zip"
    "MiDisplay-${KEEP_VER}-Windows-x64-SHA256SUMS.txt"
    "MiDisplayBLE-${KEEP_VER}.apk"
    "MiDisplayBLE-${KEEP_VER}-SHA256SUMS.txt"
  )
  MISSING_ASSETS=()
  for asset in "${REQUIRED_ASSETS[@]}"; do
    if ! grep -Fxq "ASSET=${asset}" <<< "$META_LINES"; then
      MISSING_ASSETS+=("$asset")
    fi
  done

  if (( ${#MISSING_ASSETS[@]} > 0 )); then
    echo "⏳ Release ${KEEP_TAG} 尚未齐备双端全量资产（尚缺 ${#MISSING_ASSETS[@]} 项: ${MISSING_ASSETS[*]}），暂保留旧版 Release，待另一端合流后再自动清理。"
    exit 0
  fi
fi

# 枚举所有非草稿 Release（分页拉取，避免超 30 条截断）
RELEASES_LIST="$(gh api --paginate "repos/${REPO}/releases?per_page=100" \
  --jq '.[] | select(.draft == false) | "\(.id)\t\(.tag_name)\t\(.prerelease)"')"

DELETE_IDS=()
DELETE_TAGS=()

while IFS=$'\t' read -r rel_id rel_tag rel_pre; do
  [[ -z "$rel_id" ]] && continue
  if [[ "$rel_id" == "$KEEP_ID" || "$rel_tag" == "$KEEP_TAG" ]]; then
    continue
  fi

  if [[ "$FORCE" != "1" && "$rel_pre" != "true" ]]; then
    if other_ver="$(extract_semver "$rel_tag")"; then
      if semver_gt "$other_ver" "$KEEP_VER"; then
        echo "ℹ️  检测到更新的正式 Release (${rel_tag} > ${KEEP_TAG})，跳过旧版清理以防误删最新版本。"
        exit 0
      fi
    fi
  fi

  DELETE_IDS+=("$rel_id")
  DELETE_TAGS+=("$rel_tag")
done <<< "$RELEASES_LIST"

if (( ${#DELETE_IDS[@]} == 0 )); then
  echo "✅ 仓库 ${REPO} 的 GitHub Releases 已仅保留最新版本 ${KEEP_TAG}，无需清理。"
  exit 0
fi

if [[ "$DRY_RUN" == "1" ]]; then
  echo "🔍 [dry-run] 仓库 ${REPO} 将保留 ${KEEP_TAG}，并删除以下 ${#DELETE_IDS[@]} 个旧版 Release（保留对应 Git Tag）："
  for i in "${!DELETE_IDS[@]}"; do
    echo "   - ${DELETE_TAGS[$i]} (id=${DELETE_IDS[$i]})"
  done
  exit 0
fi

deleted_count=0
for i in "${!DELETE_IDS[@]}"; do
  rel_id="${DELETE_IDS[$i]}"
  rel_tag="${DELETE_TAGS[$i]}"
  if delete_err="$(gh api -X DELETE "repos/${REPO}/releases/${rel_id}" 2>&1)"; then
    echo "🗑️  已删除旧版 GitHub Release: ${rel_tag}（保留 Git Tag）"
    deleted_count=$((deleted_count + 1))
  elif grep -qiE '404|Not Found' <<< "$delete_err"; then
    echo "ℹ️  旧版 Release ${rel_tag} 已被并发清理，跳过。"
  else
    echo "❌ 删除旧版 Release ${rel_tag} (id=${rel_id}) 失败: ${delete_err}" >&2
    exit 1
  fi
done

echo "✅ GitHub Releases 清理完成：已删除 ${deleted_count} 个旧版，当前仅保留最新版本 ${KEEP_TAG}（历史 Git Tag 均已保留）。"
