#!/usr/bin/env bash
# ==============================================================================
# Zero-Leak & Branch-Isolation Pre-Commit Guard
#
# Install locally:
#   cp scripts/pre-commit-guard.sh .git/hooks/pre-commit
#   chmod +x .git/hooks/pre-commit
# ==============================================================================

set -euo pipefail

ERRORS=0

report_error() {
  printf '\033[31m[pre-commit] BLOCKED:\033[0m %s\n' "$1" >&2
  ERRORS=$((ERRORS + 1))
}

# ------------------------------------------------------------------------------
# 1. Direct-to-Default-Branch Guard
# ------------------------------------------------------------------------------
CURRENT_BRANCH="$(git symbolic-ref --short HEAD 2>/dev/null || true)"
MERGE_HEAD_PATH="$(git rev-parse --git-path MERGE_HEAD 2>/dev/null || echo ".git/MERGE_HEAD")"

if [ "$CURRENT_BRANCH" = "main" ] || [ "$CURRENT_BRANCH" = "master" ]; then
  if git rev-parse --verify HEAD >/dev/null 2>&1; then
    if [ ! -f "$MERGE_HEAD_PATH" ]; then
      report_error "Direct commits to '$CURRENT_BRANCH' are forbidden."
      cat >&2 <<'EOF'
  Create a dedicated feature/fix/chore branch instead:
    git checkout -b feat/<short-name>
    git checkout -b fix/<short-name>
    git checkout -b refactor/<short-name>
    git checkout -b chore/<short-name>
EOF
      exit 1
    fi
  fi
fi

# Collect staged files (Added, Copied, Modified, Renamed)
STAGED_FILES="$(git -c core.quotepath=false diff --cached --name-only --diff-filter=ACMR)"

if [ -z "$STAGED_FILES" ]; then
  exit 0
fi

# ------------------------------------------------------------------------------
# 2. Optional External Secret Scanners (gitleaks / trufflehog)
# ------------------------------------------------------------------------------
if command -v gitleaks >/dev/null 2>&1; then
  if ! gitleaks protect --staged --no-banner --redact >/dev/null 2>&1; then
    report_error "gitleaks detected a potential secret in staged changes. Run 'gitleaks protect --staged --redact' for details."
  fi
elif command -v trufflehog >/dev/null 2>&1; then
  if git rev-parse --verify HEAD >/dev/null 2>&1; then
    if ! trufflehog git "file:"//. --since-commit HEAD --fail --no-update >/dev/null 2>&1; then
      report_error "trufflehog detected a potential secret in staged changes."
    fi
  fi
fi

# ------------------------------------------------------------------------------
# 3. Forbidden Filenames Check
# ------------------------------------------------------------------------------
while IFS= read -r filepath; do
  [ -z "$filepath" ] && continue
  base="${filepath##*/}"
  lower_base="$(printf '%s' "$base" | tr '[:upper:]' '[:lower:]')"

  case "$lower_base" in
    .env.example|.env.template)
      # Allowed sanitized templates
      ;;
    .env|.env.*)
      report_error "Forbidden environment file staged: $filepath (use .env.example or .env.template for sanitized placeholders)"
      ;;
    *.pem|*.key|*.p12|*.pfx|*.jks|*.kdbx)
      report_error "Forbidden key/certificate store staged: $filepath"
      ;;
    *.local|*.local.*)
      report_error "Forbidden local config file staged: $filepath"
      ;;
    *.sqlite|*.sqlite3|*.db|*.dump)
      report_error "Forbidden database/dump file staged: $filepath"
      ;;
    id_rsa|id_rsa.*|id_ed25519|id_ed25519.*|.npmrc|.pypirc|.netrc|kubeconfig|service-account*.json|firebase*.json)
      report_error "Forbidden credential/config file staged: $filepath"
      ;;
  esac
done <<EOF
$STAGED_FILES
EOF

# ------------------------------------------------------------------------------
# 4. Content Scans on Staged Added Lines (Secrets, Paths, LAN IPs, Emails)
# ------------------------------------------------------------------------------
# Extract added lines as: <file><TAB><line_number><TAB><line_content>
ADDED_LINES="$(
  git -c core.quotepath=false diff --cached --no-color -U0 --diff-filter=ACMR | awk '
    /^\+\+\+ b\// {
      file = substr($0, 7)
      next
    }
    /^@@ / {
      if (match($0, /\+[0-9]+/)) {
        line = substr($0, RSTART + 1, RLENGTH - 1) + 0
      }
      next
    }
    /^\+/ && !/^\+\+\+/ {
      print file "\t" line "\t" substr($0, 2)
      line++
    }
  '
)"

if [ -n "$ADDED_LINES" ]; then
  TAB=$'\t'
  PREFIX_START="^[^${TAB}]*${TAB}[0-9]+${TAB}"
  PREFIX="${PREFIX_START}.*"

  # Regex definitions (written so this guard script passes its own scan)
  RE_AWS='(AKIA|ASIA)[0-9A-Z]{16}'
  PAT_GIT_AUTH='(ghp_[A-Za-z0-9]{20,}|gho_[A-Za-z0-9]{20,}|github_pat_[A-Za-z0-9_]{20,}|glpat-[A-Za-z0-9_-]{16,})'
  RE_VENDOR_KEY='(sk-(proj-|ant-)?[A-Za-z0-9_-]{20,}|sk_live_[A-Za-z0-9]{16,}|xox[baprs]-[A-Za-z0-9-]{10,})'
  RE_PRIV_KEY='BEGIN[[:space:]]+(RSA|EC|OPENSSH|PGP|DSA|ENCRYPTED[[:space:]]+)?PRIVATE[[:space:]]+KEY'
  RE_BEARER='Bearer[[:space:]]+[A-Za-z0-9._~+/=-]{20,}'
  RE_LOCAL_UNIX='/(Users|home)/[A-Za-z0-9._-]+/'
  RE_LOCAL_WIN='[A-Za-z]:[/\\]Users[/\\][A-Za-z0-9._-]+[/\\]?'
  RE_FILE_URI='file:/[/]/'
  RE_LAN_IP='(.*[^0-9.])?(192\.168\.[0-9]{1,3}\.[0-9]{1,3}|10\.[0-9]{1,3}\.[0-9]{1,3}\.[0-9]{1,3}|172\.(1[6-9]|2[0-9]|3[0-1])\.[0-9]{1,3}\.[0-9]{1,3})([^0-9.]|$)'
  RE_EMAIL='[A-Za-z0-9._%+-]+@[A-Za-z0-9.-]+\.[A-Za-z]{2,}'
  RE_ALLOWED_EMAIL_DOMAIN='@(example\.(com|org|net|edu)|test\.(com|local)|localhost(\.localdomain)?|invalid|placeholder\.(com|org)|domain\.com|yourdomain\.com|users\.noreply\.github\.com|noreply\.github\.com)$'
  RE_ASSIGN_KEY='(.*[^A-Za-z0-9_])?[A-Za-z0-9_]*(API_KEY|SECRET|PASSWORD|PASSWD|TOKEN)[[:space:]]*[:=][[:space:]]*["'\'']?([^"'\''[:space:]#,;]+)["'\'']?'
  RE_PLACEHOLDER='(your[_-]|example|placeholder|changeme|change[_-]?me|replace[_-]?me|dummy|sample|insert[_-]|todo|xxxx|\*\*\*\*|^\$|^\{\{|^<|^process\.env|^os\.env|^env\.|^ENV\[|^(none|null|undefined|true|false|password|secret|token|api[_-]?key)$)'

  scan_simple() {
    local label="$1"
    local pattern="$2"
    local matches
    matches="$(printf '%s\n' "$ADDED_LINES" | grep -E "${PREFIX}(${pattern})" || true)"
    [ -z "$matches" ] && return 0
    while IFS=$'\t' read -r file lineno _content; do
      [ -z "$file" ] && continue
      report_error "${label} in ${file}:${lineno}"
    done <<EOF_MATCH
$matches
EOF_MATCH
  }

  # 4a. Known secret patterns
  scan_simple "Possible AWS access key" "$RE_AWS"
  scan_simple "Possible GitHub/GitLab token" "$PAT_GIT_AUTH"
  scan_simple "Possible OpenAI/Anthropic/Stripe/Slack key" "$RE_VENDOR_KEY"
  scan_simple "Private key material detected" "$RE_PRIV_KEY"

  # Bearer tokens (excluding placeholders)
  bearer_matches="$(printf '%s\n' "$ADDED_LINES" | grep -E "${PREFIX}(${RE_BEARER})" || true)"
  if [ -n "$bearer_matches" ]; then
    while IFS=$'\t' read -r file lineno content; do
      [ -z "$file" ] && continue
      if ! printf '%s\n' "$content" | grep -Eiq "$RE_PLACEHOLDER"; then
        report_error "Possible hardcoded Bearer token in ${file}:${lineno}"
      fi
    done <<EOF_BEARER
$bearer_matches
EOF_BEARER
  fi

  # 4b. High-entropy API_KEY / SECRET / PASSWORD / TOKEN assignments
  assign_matches="$(printf '%s\n' "$ADDED_LINES" | grep -Ei "${PREFIX_START}${RE_ASSIGN_KEY}" || true)"
  if [ -n "$assign_matches" ]; then
    while IFS=$'\t' read -r file lineno content; do
      [ -z "$file" ] && continue
      val="$(printf '%s\n' "$content" | sed -E 's/.*([Aa][Pp][Ii]_[Kk][Ee][Yy]|[Ss][Ee][Cc][Rr][Ee][Tt]|[Pp][Aa][Ss][Ss][Ww][Oo][Rr][Dd]|[Pp][Aa][Ss][Ss][Ww][Dd]|[Tt][Oo][Kk][Ee][Nn])[[:space:]]*[:=][[:space:]]*["'\'']?([^"'\''[:space:]#,;]+).*/\2/' || true)"
      if [ "${#val}" -ge 8 ] && [ "$val" != "$content" ]; then
        if ! printf '%s\n' "$val" | grep -Eiq "$RE_PLACEHOLDER"; then
          classes=0
          if printf '%s' "$val" | grep -q '[a-z]'; then classes=$((classes + 1)); fi
          if printf '%s' "$val" | grep -q '[A-Z]'; then classes=$((classes + 1)); fi
          if printf '%s' "$val" | grep -q '[0-9]'; then classes=$((classes + 1)); fi
          if printf '%s' "$val" | grep -q '[^A-Za-z0-9]'; then classes=$((classes + 1)); fi
          if [ "$classes" -ge 2 ] || [ "${#val}" -ge 16 ]; then
            report_error "Possible hardcoded secret/credential assignment in ${file}:${lineno}"
          fi
        fi
      fi
    done <<EOF_ASSIGN
$assign_matches
EOF_ASSIGN
  fi

  # 4c. Local-specific machine paths
  scan_simple "Local Unix user path detected" "$RE_LOCAL_UNIX"
  scan_simple "Local Windows user path detected" "$RE_LOCAL_WIN"
  scan_simple "Local file URI detected" "$RE_FILE_URI"

  # 4d. Hardcoded private LAN IPs
  lan_matches="$(printf '%s\n' "$ADDED_LINES" | grep -E "${PREFIX_START}${RE_LAN_IP}" || true)"
  if [ -n "$lan_matches" ]; then
    while IFS=$'\t' read -r file lineno _content; do
      [ -z "$file" ] && continue
      report_error "Hardcoded private LAN IP address detected in ${file}:${lineno}"
    done <<EOF_LAN
$lan_matches
EOF_LAN
  fi

  # 4e. Non-placeholder email addresses
  email_matches="$(printf '%s\n' "$ADDED_LINES" | grep -E "${PREFIX}(${RE_EMAIL})" || true)"
  if [ -n "$email_matches" ]; then
    while IFS=$'\t' read -r file lineno content; do
      [ -z "$file" ] && continue
      emails="$(printf '%s\n' "$content" | grep -Eo "$RE_EMAIL" || true)"
      while IFS= read -r email; do
        [ -z "$email" ] && continue
        if ! printf '%s\n' "$email" | grep -Eiq "$RE_ALLOWED_EMAIL_DOMAIN"; then
          report_error "Non-placeholder email address detected in ${file}:${lineno}"
          break
        fi
      done <<EOF_EMAILS
$emails
EOF_EMAILS
    done <<EOF_EMAIL_LINES
$email_matches
EOF_EMAIL_LINES
  fi
fi

if [ "$ERRORS" -gt 0 ]; then
  printf '\n\033[31m[pre-commit] Commit aborted (%d issue(s) found).\033[0m\n' "$ERRORS" >&2
  printf 'Fix the issues above, replace secrets/personal values with placeholders or env vars, and re-stage.\n' >&2
  exit 1
fi

exit 0
