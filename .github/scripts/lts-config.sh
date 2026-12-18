#!/usr/bin/env bash
# Derives every name the LTS automation uses from one value: the repository
# variable LTS_BRANCH, the one supported LTS tree (edera/<major>.<minor>-lts).
# Moving to a new LTS is creating its branch and changing that variable;
# nothing else in the automation names a kernel version.
#
# Prints NAME=value lines, for $GITHUB_ENV or $GITHUB_OUTPUT:
#
#   SOURCE                  the repository's default branch, where Edera work
#                           lands first
#   TARGET                  the LTS branch
#   TARGET_UPSTREAM_BRANCH  the stable branch it is rebased onto, linux-X.Y.y
#   LTS_KEY                 its short name, X.Y-lts
#   BACKPORT_PREFIX         backport/edera-X.Y-lts/pr- (the pull request number
#                           follows)
#   REBASE_PREFIX           rebase/edera-X.Y-lts/
#
# Environment: LTS_BRANCH (required). DEFAULT_BRANCH, or else GH_TOKEN and
# GITHUB_REPOSITORY to read it from GitHub.

set -euo pipefail

# Used as is, never trimmed: rebase-land.yml compares vars.LTS_BRANCH
# directly, so a padded value must fail here rather than there.
target=${LTS_BRANCH:-}
if ! [[ $target =~ ^edera/([0-9]+\.[0-9]+)-lts$ ]]; then
	echo "::error::The repository variable LTS_BRANCH must name the LTS branch, like edera/X.Y-lts; it is '${LTS_BRANCH:-}'." >&2
	exit 1
fi
version=${BASH_REMATCH[1]}

source=${DEFAULT_BRANCH:-}
[ -n "$source" ] || source=$(gh api "repos/$GITHUB_REPOSITORY" -q .default_branch)
if [ -z "$source" ] || [ "$source" = "$target" ]; then
	echo "::error::The default branch ('$source') cannot be the LTS branch." >&2
	exit 1
fi

key=${target#edera/}
echo "SOURCE=$source"
echo "TARGET=$target"
echo "TARGET_UPSTREAM_BRANCH=linux-$version.y"
echo "LTS_KEY=$key"
echo "BACKPORT_PREFIX=backport/edera-$key/pr-"
echo "REBASE_PREFIX=rebase/edera-$key/"
