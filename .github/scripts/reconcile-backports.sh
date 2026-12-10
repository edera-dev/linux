#!/usr/bin/env bash
# Finds backports that need a person, so nobody has to audit open pull
# requests by hand.
#
# The backport workflow proposes, retries and refreshes backports, and the
# weekly audit lists Edera commits the LTS branch lacks. This covers what
# happens in between: a backport that sits unreviewed, fails, conflicts or
# was closed without merging, a mainline pull request whose backport waits or
# needs attention for too long, a no-backport label with no reason given, and
# a merged pull request the backport never started for. A backport proposed
# before owners were assigned is prepared again, which assigns one.
#
#   reconcile-backports.sh fetch <dir>
#       Reads the state from GitHub into <dir> (needs GH_TOKEN and
#       GITHUB_REPOSITORY).
#   reconcile-backports.sh classify <dir> <out>
#       Decides from <dir> alone, and writes:
#         <out>/findings   key TAB markdown line, one per finding, sorted by key
#         <out>/dispatch   mainline pull requests to start a backport for,
#                          or to prepare again because it has no owner
#
# Kinds the workflow handles itself (unstarted, unowned) are listed but never
# announced.
#
# A finding's key (kind:number) stays the same from night to night while the
# problem lasts, which is how the workflow notifies only about new ones.
#
# Environment: SOURCE, TARGET and BACKPORT_PREFIX as lts-config.sh prints
# them; NOW (epoch seconds, default now), STALE_DAYS (default 3), SINCE_DAYS
# (how far back merged pull requests are checked, default 60).

set -euo pipefail

: "${SOURCE:?}" "${TARGET:?}" "${BACKPORT_PREFIX:?}"
PREFIX=$BACKPORT_PREFIX
MARKER='<!-- lts-backport-status -->'
NOW=${NOW:-$(date -u +%s)}
STALE_DAYS=${STALE_DAYS:-3}
SINCE_DAYS=${SINCE_DAYS:-60}

fetch() {
	local dir=$1 R=$GITHUB_REPOSITORY since n
	mkdir -p "$dir"
	since=$(date -u -d "@$((NOW - SINCE_DAYS * 86400))" +%Y-%m-%d)
	gh pr list --repo "$R" --base "$TARGET" --state open --limit 300 \
		--json number,title,url,headRefName,createdAt,reviewDecision,mergeable,statusCheckRollup,assignees,reviewRequests,autoMergeRequest \
		-q "[.[] | select(.headRefName | startswith(\"$PREFIX\"))]" >"$dir/open.json"
	gh pr list --repo "$R" --base "$TARGET" --state closed --limit 300 \
		--search "closed:>=$since" --json number,url,headRefName,mergedAt,closedAt \
		-q "[.[] | select(.headRefName | startswith(\"$PREFIX\"))]" >"$dir/closed.json"
	gh pr list --repo "$R" --base "$SOURCE" --state merged --limit 300 \
		--search "merged:>=$since" --json number,title,url,author,mergedAt,headRefName,labels,body >"$dir/merged.raw.json"
	# Each merged pull request's backport status line, and whether anyone
	# gave a reason for no-backport in a comment.
	echo '{}' >"$dir/comments.json"
	for n in $(jq -r '.[] | select(.headRefName | startswith("rebase/") | not) | .number' "$dir/merged.raw.json"); do
		gh api --paginate "repos/$R/issues/$n/comments" -q '.[] | {body}' |
			jq -s --arg m "$MARKER" '{
				status: ([.[] | select(.body | startswith($m)) | .body | split("\n")[1] // ""][0] // null),
				reason: any(.[]; .body | test("(?im)^\\s*no backport:\\s*\\S"))
			}' >"$dir/c.json"
		jq --arg n "$n" --slurpfile c "$dir/c.json" '. + {($n): $c[0]}' "$dir/comments.json" >"$dir/c2.json"
		mv "$dir/c2.json" "$dir/comments.json"
	done
	rm -f "$dir/c.json"
	jq --slurpfile c "$dir/comments.json" '[.[] | . + {
			status: ($c[0][.number | tostring].status // null),
			reason: (($c[0][.number | tostring].reason // false) or ((.body // "") | test("(?im)^\\s*no backport:\\s*\\S")))
		} | del(.body)]' "$dir/merged.raw.json" >"$dir/merged.json"
	rm -f "$dir/merged.raw.json" "$dir/comments.json"
}

classify() {
	local dir=$1 out=$2
	mkdir -p "$out"
	jq -rn --argjson now "$NOW" --argjson stale "$((STALE_DAYS * 86400))" --arg prefix "$PREFIX" --arg target "$TARGET" \
		--slurpfile open "$dir/open.json" --slurpfile closed "$dir/closed.json" --slurpfile merged "$dir/merged.json" '
		def age($t): ($now - ($t | fromdateiso8601));
		def days($t): (age($t) / 86400 | floor);
		def who($l): if ($l | length) == 0 then "nobody" else ($l | map("@" + .) | join(", ")) end;
		def link($p): "[#\($p.number)](\($p.url))";
		def labelled($p; $l): any($p.labels[]?; .name == $l);
		def mainline_of($b): ($b.headRefName | ltrimstr($prefix));
		def failing($p): [$p.statusCheckRollup[]?
			| select((.conclusion // .state // "") as $s
				| ["FAILURE", "ERROR", "TIMED_OUT", "CANCELLED", "ACTION_REQUIRED", "STARTUP_FAILURE"] | index($s))
			| (.context // .name)];

		$open[0] as $open | $closed[0] as $closed | $merged[0] as $merged
		| ($open | map(mainline_of(.)) ) as $in_flight
		| (
			($open[] | . as $b
			| who([$b.assignees[]?.login]) as $owner
			| who([$b.reviewRequests[]? | .login // empty]) as $asked
			| (if ($b.assignees | length) == 0 then
				["unowned:\($b.number)", "- \(link($b)) has no owner, so it is being prepared again to get one, a code-owner reviewer and auto-merge."]
			  else empty end),
			  (if $b.mergeable == "CONFLICTING" then
				["conflict:\($b.number)", "- \(link($b)) conflicts with `\($target)`; the nightly refresh could not rebuild it. Owner \($owner)."]
			  else empty end),
			  (failing($b) as $f | if ($f | length) > 0 then
				["failing:\($b.number)", "- \(link($b)) has failing checks: \($f | unique | join(", ")). Owner \($owner)."]
			  else empty end),
			  (if $b.reviewDecision != "APPROVED" and age($b.createdAt) > $stale then
				["unreviewed:\($b.number)", "- \(link($b)) has waited \(days($b.createdAt)) days for an approval. Owner \($owner), review requested from \($asked)."]
			  else empty end),
			  (if $b.reviewDecision == "APPROVED" and $b.autoMergeRequest == null and $b.mergeable != "CONFLICTING" then
				["approved:\($b.number)", "- \(link($b)) is approved but not set to merge, because the checker or a build flagged it. Owner \($owner) has to merge it or say why not."]
			  else empty end)),

			($merged[] | . as $m
			| select($m.headRefName | startswith("rebase/") | not)
			| (if labelled($m; "backport-needs-attention") then
				["attention:\($m.number)", "- \(link($m)) \($m.title): the backport needs a decision; see the status comment. Owner @\($m.author.login)."]
			  else empty end),
			  (if labelled($m; "backport-waiting") and age($m.mergedAt) > $stale then
				["waiting:\($m.number)", "- \(link($m)) \($m.title): merged \(days($m.mergedAt)) days ago and its backport is still waiting for earlier ones. Owner @\($m.author.login)."]
			  else empty end),
			  (if labelled($m; "no-backport") and ($m.reason | not) then
				["noreason:\($m.number)", "- \(link($m)) \($m.title) is labelled `no-backport` with no reason. Add a `No backport: <reason>` line to its description or a comment. Owner @\($m.author.login)."]
			  else empty end),
			  (if ($m.status == null) and (labelled($m; "no-backport") | not) and age($m.mergedAt) > 10800 then
				["unstarted:\($m.number)", "- \(link($m)) \($m.title): merged \(days($m.mergedAt)) days ago and no backport was ever started. A backport has been dispatched."]
			  else empty end),
			  ([$closed[] | select(mainline_of(.) == ($m.number | tostring)) | select(.mergedAt == null)] as $gone
			  | if ($gone | length) > 0
				and (($in_flight | index($m.number | tostring)) | not)
				and (labelled($m; "no-backport") | not)
				and (($m.status // "") | test("not needed|waiting|needs attention") | not)
				and ([$closed[] | select(mainline_of(.) == ($m.number | tostring)) | select(.mergedAt != null)] | length) == 0
			    then
				["closed:\($m.number)", "- \(link($m)) \($m.title): its backport \(link($gone | max_by(.closedAt))) was closed without merging and nothing replaced it. Label it `no-backport` with a reason, or run the backport again. Owner @\($m.author.login)."]
			    else empty end))
		) | @tsv' | sort -t: -k1,1 -k2,2n >"$out/findings.raw"
	# @tsv escapes tabs and backslashes in the line; neither occurs in titles
	# GitHub shows, and keys never contain them.
	cp "$out/findings.raw" "$out/findings"
	rm "$out/findings.raw"
	# Backports to start, or to prepare again: by mainline pull request.
	{
		sed -n 's/^unstarted:\([0-9]*\)\t.*/\1/p' "$out/findings"
		sed -n 's/^unowned:\([0-9]*\)\t.*/\1/p' "$out/findings" | while read -r b; do
			jq -r --argjson b "$b" --arg p "$PREFIX" '.[] | select(.number == $b) | .headRefName | ltrimstr($p)' "$dir/open.json"
		done
	} | sort -un >"$out/dispatch"
}

case ${1:-} in
fetch) [ $# -eq 2 ] || { echo "usage: $0 fetch <dir>" >&2; exit 2; }; fetch "$2" ;;
classify) [ $# -eq 3 ] || { echo "usage: $0 classify <dir> <out>" >&2; exit 2; }; classify "$2" "$3" ;;
*) echo "usage: $0 fetch <dir> | classify <dir> <out>" >&2; exit 2 ;;
esac
