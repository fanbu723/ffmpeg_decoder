#!/usr/bin/env bash
# 验证 skills 模块：frontmatter、引用文件和安装链接。
set -uo pipefail

MODULE_NAME="skills"
MODULE_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd -P)"
TARGET=""
SCOPE=""
PROJECT_DIR=""
FAIL_COUNT=0
WARN_COUNT=0

pass() { printf 'PASS  [%s] %s\n' "$MODULE_NAME" "$*"; }
warn() { printf 'WARN  [%s] %s\n' "$MODULE_NAME" "$*"; WARN_COUNT=$((WARN_COUNT + 1)); }
bad()  { printf 'FAIL  [%s] %s\n' "$MODULE_NAME" "$*"; FAIL_COUNT=$((FAIL_COUNT + 1)); }
skip() { printf 'SKIP  [%s] %s\n' "$MODULE_NAME" "$*"; }

abspath() {
  case "$1" in
    /*) printf '%s' "$1" ;;
    *) printf '%s/%s' "$PWD" "$1" ;;
  esac
}

expand_home() {
  case "$1" in
    "~") printf '%s' "$HOME" ;;
    "~/"*) printf '%s/%s' "$HOME" "${1#\~/}" ;;
    *) printf '%s' "$1" ;;
  esac
}

default_target() {
  if [ "$SCOPE" = "project" ]; then
    local dir="$PROJECT_DIR"
    [ -n "$dir" ] || dir="$PWD"
    dir="$(expand_home "$dir")"
    dir="$(abspath "$dir")"
    dir="${dir%/}"
    printf '%s/.agents/skills' "$dir"
    return 0
  fi

  local agents="${DSH_AGENTS_HOME:-}"
  case "$agents" in
    *[![:space:]]*) ;;
    *) agents="" ;;
  esac
  [ -n "$agents" ] || agents="$HOME/.agents"
  agents="$(expand_home "$agents")"
  agents="${agents%/}"
  printf '%s/skills' "$agents"
}

frontmatter_value() {
  awk -v key="$2" '
    NR == 1 {
      if ($0 != "---") exit 1
      infm = 1
      next
    }
    infm && $0 == "---" { closed = 1; exit }
    infm && !found && index($0, key ":") == 1 {
      value = $0
      sub("^" key ":[[:space:]]*", "", value)
      found = 1
    }
    END {
      if (!closed || !found) exit 1
      print value
    }
  ' "$1"
}

clean_value() {
  printf '%s' "$1" | sed \
    -e 's/^[[:space:]]*//' \
    -e 's/[[:space:]]*$//' \
    -e 's/^"//' \
    -e 's/"$//' \
    -e "s/^'//" \
    -e "s/'$//"
}

resolve_link() {
  local link_path="$1" value
  value="$(readlink "$link_path")" || return 1
  case "$value" in
    /*) printf '%s' "$value" ;;
    *) printf '%s/%s' "$(cd "$(dirname "$link_path")" && pwd -P)" "$value" ;;
  esac
}

while [ $# -gt 0 ]; do
  case "$1" in
    --target)
      shift; [ $# -gt 0 ] || { echo "verify: --target 需要路径" >&2; exit 64; }; TARGET="$1" ;;
    --user) SCOPE="user" ;;
    --project)
      SCOPE="project"
      if [ $# -gt 1 ]; then
        case "$2" in
          -*) ;;
          *) PROJECT_DIR="$2"; shift ;;
        esac
      fi
      ;;
    -h|--help)
      cat <<'EOF'
Usage: verify.sh [options]

  --user          验证用户主目录技能根（默认）
  --project [DIR] 验证项目级 DIR/.agents/skills（DIR 默认当前目录）
  --target DIR    直接指定验证根目录（优先级最高）
  -h, --help      显示帮助
EOF
      exit 0
      ;;
    *) echo "verify: 未知参数 $1" >&2; exit 64 ;;
  esac
  shift
done

if [ -z "$SCOPE" ]; then
  SCOPE="${SKILLS_SCOPE:-user}"
fi
case "$SCOPE" in
  user|project) ;;
  *) echo "verify: 未知 scope: ${SCOPE}（可选 user / project）" >&2; exit 64 ;;
esac
if [ "$SCOPE" = "project" ]; then
  [ -n "$PROJECT_DIR" ] || PROJECT_DIR="${SKILLS_PROJECT_DIR:-$PWD}"
  PROJECT_DIR="$(expand_home "$PROJECT_DIR")"
  PROJECT_DIR="$(abspath "$PROJECT_DIR")"
  if [ ! -d "$PROJECT_DIR" ]; then
    echo "verify: 项目目录不存在: $PROJECT_DIR" >&2
    exit 64
  fi
fi

if [ -z "$TARGET" ]; then
  TARGET="${SKILLS_TARGET:-}"
  case "$TARGET" in
    *[![:space:]]*) ;;
    *) TARGET="" ;;
  esac
  [ -n "$TARGET" ] || TARGET="$(default_target)"
fi
TARGET="$(expand_home "$TARGET")"
TARGET="$(abspath "$TARGET")"

case "$SCOPE" in
  project) printf 'SCOPE [%s] 项目级: %s\n' "$MODULE_NAME" "$PROJECT_DIR" >&2 ;;
  *) printf 'SCOPE [%s] 用户级\n' "$MODULE_NAME" >&2 ;;
esac

if [ -f "$MODULE_DIR/dev-mode/SKILL.md" ]; then
  pass "总纲存在: dev-mode/SKILL.md"
else
  bad "缺少总纲: dev-mode/SKILL.md"
fi

if [ -f "$MODULE_DIR/dev-mode/references/SKILL_AUTHORING.md" ]; then
  pass "skill 编写规范存在: dev-mode/references/SKILL_AUTHORING.md"
else
  bad "缺少 skill 编写规范: dev-mode/references/SKILL_AUTHORING.md"
fi

if [ -f "$MODULE_DIR/dev-mode/references/UNIX_PHILOSOPHY.md" ]; then
  pass "Unix 设计哲学映射存在: dev-mode/references/UNIX_PHILOSOPHY.md"
else
  bad "缺少 Unix 设计哲学映射: dev-mode/references/UNIX_PHILOSOPHY.md"
fi

for stage in temp dev test; do
  [ -d "$MODULE_DIR/$stage" ] || continue
  if command -v git >/dev/null 2>&1 && git -C "$MODULE_DIR" rev-parse --is-inside-work-tree >/dev/null 2>&1; then
    if git -C "$MODULE_DIR" check-ignore -q "$stage"; then
      pass "候选目录已被忽略: $stage"
    else
      bad "候选目录未被 .gitignore 忽略: $stage"
    fi
    if [ -n "$(git -C "$MODULE_DIR" ls-files "$stage")" ]; then
      bad "候选目录含已跟踪文件: $stage"
    fi
  else
    warn "非 git 仓库，跳过候选目录忽略检查: $stage"
  fi
done

skill_count=0
for skill_md in "$MODULE_DIR"/*/SKILL.md; do
  [ -f "$skill_md" ] || continue
  skill_dir="${skill_md%/SKILL.md}"
  dir_name="$(basename "$skill_dir")"
  case "$dir_name" in temp|dev|test) continue ;; esac
  skill_count=$((skill_count + 1))

  if raw_name="$(frontmatter_value "$skill_md" name)" && raw_desc="$(frontmatter_value "$skill_md" description)"; then
    name="$(clean_value "$raw_name")"
    desc="$(clean_value "$raw_desc")"
    if [ -z "$name" ] || [ -z "$desc" ]; then
      bad "$dir_name/SKILL.md frontmatter 的 name/description 不能为空"
    elif ! printf '%s\n' "$name" | grep -Eq '^[a-z0-9]+(-[a-z0-9]+)*$'; then
      bad "$dir_name/SKILL.md 的 name 不是 kebab-case: $name"
    elif [ "$name" != "$dir_name" ]; then
      bad "$dir_name/SKILL.md 的 name 与目录名不一致: $name"
    else
      pass "skill 元数据有效: $name"
    fi
  else
    bad "$dir_name/SKILL.md 缺少合法 YAML frontmatter（需 name/description）"
  fi

  if [ "$dir_name" != "dev-mode" ]; then
    if grep -q '上位总纲.*dev-mode' "$skill_md"; then
      pass "$dir_name 已声明上位总纲 dev-mode"
    else
      bad "$dir_name/SKILL.md 未声明上位总纲 dev-mode"
    fi

    missing=""
    for section in 适用范围 不适用 项目适配 验证 检查表; do
      grep -qE "^## .*${section}" "$skill_md" || missing="$missing $section"
    done
    if [ -z "$missing" ]; then
      pass "$dir_name 结构完整"
    else
      bad "$dir_name 缺少章节:$missing"
    fi
  else
    pass "dev-mode 为总纲，跳过通用章节检查"
  fi

  skill_lines="$(wc -l < "$skill_md" | tr -d ' ')"
  if [ "$skill_lines" -gt 300 ]; then
    warn "$dir_name/SKILL.md 超过 300 行: $skill_lines"
  else
    pass "$dir_name 行数: $skill_lines"
  fi

  missing_refs=""
  while IFS= read -r ref; do
    [ -n "$ref" ] || continue
    [ -f "$skill_dir/$ref" ] || missing_refs="$missing_refs $ref"
  done < <(grep -oE 'references/[A-Za-z0-9._/-]+\.md' "$skill_md" 2>/dev/null | sort -u)
  if [ -n "$missing_refs" ]; then
    bad "$dir_name 引用文件缺失:$missing_refs"
  else
    pass "$dir_name 引用文件完整"
  fi

  dst="$TARGET/$dir_name"
  if [ -L "$dst" ]; then
    if resolved="$(resolve_link "$dst")" && [ "$resolved" = "$skill_dir" ]; then
      pass "已安装: $dir_name -> $skill_dir"
    else
      warn "目标链接指向别处: $dst"
    fi
  elif [ -e "$dst" ]; then
    warn "目标存在但不是符号链接: $dst"
  else
    warn "未安装: $dst"
  fi
done

if [ "$skill_count" -eq 0 ]; then
  bad "未找到 skills/*/SKILL.md"
else
  pass "发现 $skill_count 个 skill"
fi

while IFS= read -r file; do
  if grep -nE '/(home|Users|root)/[A-Za-z0-9._-]+' "$file" >/dev/null 2>&1; then
    bad "发现写死用户目录: ${file#"$MODULE_DIR"/}"
  fi
  if grep -n 'nofar' "$file" >/dev/null 2>&1; then
    bad "发现项目专用名称 nofar: ${file#"$MODULE_DIR"/}"
  fi
done < <(find "$MODULE_DIR" \( -path "$MODULE_DIR/temp" -o -path "$MODULE_DIR/dev" -o -path "$MODULE_DIR/test" \) -prune -o -type f -name '*.md' -print)

printf '\n验证完成：FAIL=%s WARN=%s\n' "$FAIL_COUNT" "$WARN_COUNT"
[ "$FAIL_COUNT" -eq 0 ] || exit 1
exit 0
