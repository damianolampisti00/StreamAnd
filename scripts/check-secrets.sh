#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# Fails when tracked (or staged) files contain private values that must never
# be published: personal network addresses, tunnel names, private keys,
# tokens. Run it before every push; as a hook:
#   ln -s ../../scripts/check-secrets.sh .git/hooks/pre-commit
#
# Extra private words (your hostnames, user names...) can go in
# .git/info/secret-words, one per line: that file is never committed.
cd "$(git rev-parse --show-toplevel)" || exit 2
PATTERNS='192\.168\.[0-9]+\.[0-9]+|10\.[0-9]+\.[0-9]+\.[0-9]+|BEGIN [A-Z ]*PRIVATE KEY|hubkey=[A-Za-z0-9_-]{16,}|token=[A-Za-z0-9_-]{16,}|Bearer [A-Za-z0-9_-]{16,}|gh[pousr]_[A-Za-z0-9]{20,}'
FILES=$(git ls-files; git diff --cached --name-only --diff-filter=AM)
FILES=$(echo "$FILES" | sort -u | grep -v -e '^client/third_party/' -e '^client/assets/cacert.pem$' -e '^LICENSE$')
status=0
if echo "$FILES" | xargs -r grep -nIE "$PATTERNS" -- 2>/dev/null; then
    status=1
fi
if [ -s .git/info/secret-words ]; then
    if echo "$FILES" | xargs -r grep -nIiF -f .git/info/secret-words -- 2>/dev/null; then
        status=1
    fi
fi
[ $status = 0 ] && echo "check-secrets: clean" || echo "check-secrets: private values found (above)" >&2
exit $status
