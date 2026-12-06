#!/usr/bin/env bash
# ==============================================================================
# Direct-to-Default-Branch Pre-Push Guard
#
# Install locally:
#   cp scripts/pre-push-guard.sh .git/hooks/pre-push
#   chmod +x .git/hooks/pre-push
# ==============================================================================

set -euo pipefail

while read -r _local_ref _local_sha remote_ref _remote_sha || [ -n "${remote_ref:-}" ]; do
  [ -z "${remote_ref:-}" ] && continue

  if [ "$remote_ref" = "refs/heads/main" ] || [ "$remote_ref" = "refs/heads/master" ]; then
    branch="${remote_ref#refs/heads/}"
    printf '\033[31m[pre-push] BLOCKED:\033[0m Direct pushes to '\''%s'\'' are forbidden.\n' "$branch" >&2
    cat >&2 <<'EOF'
  Land changes via a GitHub Pull Request instead (prefer T3 Code's
  pull_request_create / pull_request_merge tools when available).
EOF
    exit 1
  fi
done

exit 0
