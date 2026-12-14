#!/usr/bin/env bash
# skills 安装记录：机器本地 TSV，记录每个安装根，供 sync.sh 一键同步。
# 由 install.sh / uninstall.sh / sync.sh source；不单独执行。
# 字段：installed_at  scope  project  target  source
# 约定：scope=user 时 project 为 "-"；路径均按绝对路径记录。

SKILLS_LIB_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd -P)"
SKILLS_REPO_ROOT="${DOTFILES_ROOT:-$(cd "$SKILLS_LIB_DIR/.." && pwd -P)}"
SKILLS_REGISTRY_FILE="${SKILLS_STATE_FILE:-$SKILLS_REPO_ROOT/.state/skills-installs.tsv}"

# 覆盖写入一条记录；同一 target 只保留最新一条。
registry_put() {
  local file="$1" scope="$2" project="$3" target="$4" source="$5"
  local stamp tmp

  mkdir -p "$(dirname "$file")" || return 1
  tmp="$(mktemp "${file}.XXXXXX")" || return 1
  stamp="$(date -u '+%Y-%m-%dT%H:%M:%SZ')"

  {
    printf '# dotfiles skills installs v1\n'
    printf '# installed_at\tscope\tproject\ttarget\tsource\n'
    if [ -f "$file" ]; then
      awk -F '\t' -v t="$target" '
        BEGIN { OFS = "\t" }
        /^#/ || NF < 5 { next }
        $4 != t { print }
      ' "$file"
    fi
    printf '%s\t%s\t%s\t%s\t%s\n' "$stamp" "$scope" "$project" "$target" "$source"
  } >"$tmp" || { rm -f "$tmp"; return 1; }

  mv "$tmp" "$file"
}

# 删除某个 target 的记录；文件不存在时视为成功。
registry_remove() {
  local file="$1" target="$2" tmp

  [ -f "$file" ] || return 0
  tmp="$(mktemp "${file}.XXXXXX")" || return 1

  {
    printf '# dotfiles skills installs v1\n'
    printf '# installed_at\tscope\tproject\ttarget\tsource\n'
    awk -F '\t' -v t="$target" '
      BEGIN { OFS = "\t" }
      /^#/ || NF < 5 { next }
      $4 != t { print }
    ' "$file"
  } >"$tmp" || { rm -f "$tmp"; return 1; }

  mv "$tmp" "$file"
}

# 输出所有有效记录（跳过注释/损坏行）。
registry_rows() {
  local file="$1"
  [ -f "$file" ] || return 0
  awk -F '\t' '/^#/ || NF < 5 { next } { print }' "$file"
}

registry_has_target() {
  local file="$1" target="$2"
  [ -f "$file" ] || return 1
  awk -F '\t' -v t="$target" '
    /^#/ || NF < 5 { next }
    $4 == t { found = 1 }
    END { exit found ? 0 : 1 }
  ' "$file"
}
