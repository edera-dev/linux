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
#         <out>/dispatch.keys  finding key TAB mainline pull request, for
#                          each backport to start or prepare again; plan
#                          turns it into <out>/dispatch
#
# Kinds the workflow handles itself (unstarted, unowned, justified,
# refreshing) are announced only if they are still there the next night.
#
#   reconcile-backports.sh has-reason
#       Exits 0 if the text on stdin gives a "No backport: <reason>" line.
#       The backport workflow uses this, so both apply one rule.
#   reconcile-backports.sh plan <out> <before> [<before epoch>]
#       Decides what is dispatched and announced (see plan below).
#   reconcile-backports.sh marker <before>
#       Reads the tracking issue's body on stdin, writes the keys its last
#       run recorded to <before>, and prints when that run happened.
#   reconcile-backports.sh render <out> <run url> [<audit issue url>]
#       Prints the tracking issue's body from <out>/findings. Its first line
#       records every key, for the next night to compare against.
#
# A finding's key (kind:number) stays the same from night to night while the
# problem lasts, which is how the workflow notifies only about new ones.
#
# Environment: SOURCE, TARGET and BACKPORT_PREFIX as lts-config.sh prints
# them; REFRESHING, the mainline pull requests retry-backports.sh just
# dispatched again (a conflict there is being rebuilt, not stuck); NOW
# (epoch seconds, default now), STALE_DAYS (default 3), SINCE_DAYS
# (how far back merged pull requests are checked, default 60).

set -euo pipefail

need_names() { : "${SOURCE:?}" "${TARGET:?}" "${BACKPORT_PREFIX:?}"; PREFIX=$BACKPORT_PREFIX; }
MARKER='<!-- lts-backport-status -->'
NOW=${NOW:-$(date -u +%s)}
STALE_DAYS=${STALE_DAYS:-3}
SINCE_DAYS=${SINCE_DAYS:-60}

# has_reason: whether the text on stdin gives a reason for no-backport, as a
# line "No backport: <reason>" in any case. The backport workflow asks this
# too, so both always agree. A line with nothing after the colon is no
# reason, carriage return or not.
has_reason() {
	local text
	text=$(tr -d '\r')
	grep -qiE '^[[:space:]]*no backport:[[:space:]]*[^[:space:]]' <<<"$text"
}

fetch() {
	local dir=$1 R=$GITHUB_REPOSITORY since n body
	need_names
	mkdir -p "$dir"
	since=$(date -u -d "@$((NOW - SINCE_DAYS * 86400))" +%Y-%m-%d)
	gh pr list --repo "$R" --base "$TARGET" --state open --limit 300 \
		--json number,title,url,headRefName,createdAt,reviewDecision,mergeable,statusCheckRollup,assignees,reviewRequests,autoMergeRequest \
		-q "[.[] | select(.headRefName | startswith(\"$PREFIX\"))]" >"$dir/open.json"
	gh pr list --repo "$R" --base "$TARGET" --state closed --limit 300 \
		--search "closed:>=$since" --json number,url,headRefName,headRefOid,mergedAt,closedAt \
		-q "[.[] | select(.headRefName | startswith(\"$PREFIX\"))]" >"$dir/closed.json"
	gh pr list --repo "$R" --base "$SOURCE" --state merged --limit 300 \
		--search "merged:>=$since" --json number,title,url,author,mergedAt,headRefName,labels,body >"$dir/merged.raw.json"
	# Each merged pull request's backport status line, whether it names an
	# owner, and whether the description or a comment gives a reason for
	# no-backport (has_reason).
	echo '{}' >"$dir/comments.json"
	for n in $(jq -r '.[] | select(.headRefName | startswith("rebase/") | not) | .number' "$dir/merged.raw.json"); do
		gh api --paginate "repos/$R/issues/$n/comments" -q '.[] | {body}' | jq -s . >"$dir/c.json"
		body=$(jq -r --argjson n "$n" '.[] | select(.number == $n) | .body // ""' "$dir/merged.raw.json")
		reason=false
		if { printf '%s\n' "$body"; jq -r '.[].body' "$dir/c.json"; } | has_reason; then reason=true; fi
		jq --arg n "$n" --arg m "$MARKER" --argjson reason "$reason" --slurpfile c "$dir/c.json" '. + {($n): {
				status: ([$c[0][] | select(.body | startswith($m)) | .body | split("\n")[1] // ""][0] // null),
				owner_line: any($c[0][]; (.body | startswith($m)) and (.body | test("(?m)^Owner: "))),
				owner: ([$c[0][] | select(.body | startswith($m)) | .body | capture("(?m)^Owner: @(?<o>[A-Za-z0-9-]+)\\.") | .o][0] // null),
				reason: $reason
			}}' "$dir/comments.json" >"$dir/c2.json"
		mv "$dir/c2.json" "$dir/comments.json"
	done
	rm -f "$dir/c.json"
	jq --slurpfile c "$dir/comments.json" '[.[] | . + {
			status: ($c[0][.number | tostring].status // null),
			owner_line: ($c[0][.number | tostring].owner_line // false),
			owner: ($c[0][.number | tostring].owner // null),
			reason: ($c[0][.number | tostring].reason // false)
		} | del(.body)]' "$dir/merged.raw.json" >"$dir/merged.json"
	rm -f "$dir/merged.raw.json" "$dir/comments.json"
}

classify() {
	local dir=$1 out=$2
	need_names
	mkdir -p "$out"
	jq -rn --argjson now "$NOW" --argjson stale "$((STALE_DAYS * 86400))" --arg prefix "$PREFIX" --arg target "$TARGET" \
		--arg refreshing "${REFRESHING:-}" \
		--slurpfile open "$dir/open.json" --slurpfile closed "$dir/closed.json" --slurpfile merged "$dir/merged.json" '
		def age($t): ($now - ($t | fromdateiso8601));
		def days($t): (age($t) / 86400 | floor);
		def who($l): if ($l | length) == 0 then "nobody" else ($l | map("@" + .) | join(", ")) end;
		def link($p): "[#\($p.number)](\($p.url))";
		def labelled($p; $l): any($p.labels[]?; .name == $l);
		def mainline_of($b): ($b.headRefName | ltrimstr($prefix));
		# The backport'"'"'s owner as the status comment names it, else the
		# mainline author when that is a person.
		def owner_of($m): ($m.owner // ($m.author.login | select(startswith("app/") | not)) // null)
			| if . == null then "unknown" else "@" + . end;
		def failing($p): [$p.statusCheckRollup[]?
			| select((.conclusion // .state // "") as $s
				| ["FAILURE", "ERROR", "TIMED_OUT", "CANCELLED", "ACTION_REQUIRED", "STARTUP_FAILURE"] | index($s))
			| (.context // .name)];

		$open[0] as $open | $closed[0] as $closed | $merged[0] as $merged
		| ($refreshing | split(" ") | map(select(. != ""))) as $refreshing
		| ($merged | map({key: (.number | tostring), value: .}) | from_entries) as $by_number
		| ($open | map(mainline_of(.)) ) as $in_flight
		| (
			($open[] | . as $b
			| who([$b.assignees[]?.login]) as $owner
			| who([$b.reviewRequests[]? | .login // empty]) as $asked
			| $by_number[mainline_of($b)] as $m
			| (if ($b.assignees | length) > 0 then empty
			  elif $m != null and ($m.owner_line | not) then
				# Proposed before owners were assigned: preparing it again
				# assigns one. Done once; the status comment then says who.
				["unowned:\($b.number)", "- \(link($b)) was proposed before backports had owners, so it is being prepared again to get one, a code-owner reviewer and auto-merge."]
			  else
				["unassigned:\($b.number)", "- \(link($b)) has no assignee: its owner could not be assigned. Assign whoever should see it through."]
			  end),
			  (if $b.mergeable == "CONFLICTING" and ($refreshing | index(mainline_of($b))) then
				["refreshing:\($b.number)", "- \(link($b)) conflicts with `\($target)` after tonight'"'"'s rebase and is being rebuilt."]
			  elif $b.mergeable == "CONFLICTING" then
				["conflict:\($b.number)", "- \(link($b)) conflicts with `\($target)`; the nightly refresh could not rebuild it. Owner \($owner)."]
			  else empty end),
			  (failing($b) as $f | if ($f | length) > 0 then
				["failing:\($b.number)", "- \(link($b)) has failing checks: \($f | unique | join(", ")). Owner \($owner)."]
			  else empty end),
			  (if $b.reviewDecision != "APPROVED" and age($b.createdAt) > $stale then
				["unreviewed:\($b.number)", "- \(link($b)) has waited \(days($b.createdAt)) days for an approval. Owner \($owner), review requested from \($asked)."]
			  else empty end),
			  (if $b.reviewDecision == "APPROVED" and $b.autoMergeRequest == null and $b.mergeable != "CONFLICTING" then
				["approved:\($b.number)", "- \(link($b)) is approved but not set to merge. Owner \($owner) has to merge it or say why not."]
			  else empty end)),

			($merged[] | . as $m
			| select($m.headRefName | startswith("rebase/") | not)
			| (if labelled($m; "backport-needs-attention") and labelled($m; "no-backport") and $m.reason then
				# The reason was added after the fact: running the backport
				# again settles it as skipped and clears the label.
				["justified:\($m.number)", "- \(link($m)) \($m.title) now gives its reason for `no-backport`, so it is being settled."]
			  elif labelled($m; "backport-needs-attention") and (labelled($m; "no-backport") | not) then
				["attention:\($m.number)", "- \(link($m)) \($m.title): the backport needs a decision; see the status comment. Owner \(owner_of($m))."]
			  else empty end),
			  (if labelled($m; "backport-waiting") and age($m.mergedAt) > $stale then
				["waiting:\($m.number)", "- \(link($m)) \($m.title): merged \(days($m.mergedAt)) days ago and its backport is still waiting for earlier ones. Owner \(owner_of($m))."]
			  else empty end),
			  (if labelled($m; "no-backport") and ($m.reason | not) then
				["noreason:\($m.number)", "- \(link($m)) \($m.title) is labelled `no-backport` with no reason. Add a `No backport: <reason>` line to its description or a comment. Owner \(owner_of($m))."]
			  else empty end),
			  # A backport run can take over six hours before it writes its
			  # status, so only one older than twelve has really not started.
			  (if ($m.status == null) and (labelled($m; "no-backport") | not) and age($m.mergedAt) > 43200 then
				["unstarted:\($m.number)", "- \(link($m)) \($m.title): merged \(days($m.mergedAt)) days ago and no backport was ever started. A backport has been dispatched."]
			  else empty end),
			  ([$closed[] | select(mainline_of(.) == ($m.number | tostring)) | select(.mergedAt == null)] as $gone
			  | if ($gone | length) > 0
				and (($in_flight | index($m.number | tostring)) | not)
				and (labelled($m; "no-backport") | not)
				and (($m.status // "") | test("not needed|waiting|needs attention") | not)
				and ([$closed[] | select(mainline_of(.) == ($m.number | tostring)) | select(.mergedAt != null)] | length) == 0
			    then
				["closed:\($m.number)", "- \(link($m)) \($m.title): its backport \(link($gone | max_by(.closedAt))) was closed without merging and nothing replaced it. Label it `no-backport` with a reason, or run the backport again. Owner \(owner_of($m))."]
			    else empty end))
		) | @tsv' | sort -t: -k1,1 -k2,2n >"$out/findings.raw"
	# @tsv escapes tabs and backslashes in the line; neither occurs in titles
	# GitHub shows, and keys never contain them.
	cp "$out/findings.raw" "$out/findings"
	rm "$out/findings.raw"
	# Backports to start, or to prepare again: the finding's key and the
	# mainline pull request to dispatch. plan narrows this to <out>/dispatch.
	# One retry-backports.sh already dispatched tonight (REFRESHING) is left
	# to that run.
	{
		awk -F'\t' -v OFS='\t' '$1 ~ /^(unstarted|justified):[0-9]+$/ { n = $1; sub(/^[a-z]+:/, "", n); print $1, n }' "$out/findings"
		awk -F'\t' '$1 ~ /^unowned:[0-9]+$/ { print $1 }' "$out/findings" | while read -r key; do
			jq -r --arg key "$key" --argjson b "${key#unowned:}" --arg p "$PREFIX" \
				'.[] | select(.number == $b) | "\($key)\t\(.headRefName | ltrimstr($p))"' "$dir/open.json"
		done
	} | awk -F'\t' -v refreshing=" ${REFRESHING:-} " 'index(refreshing, " " $2 " ") == 0' >"$out/dispatch.keys"
}

HANDLED='^(unstarted|unowned|justified|refreshing):'

# Runs of a dispatched backport can take over six hours, so a finding the
# workflow handles itself is judged again only this long after it was
# dispatched.
SETTLE_SECONDS=$((20 * 3600))

# plan <out> <before> [<before epoch>]: decides what this run dispatches and
# announces, given the keys the previous run recorded (one per line, from
# the issue) and when it ran. A finding the workflow handles itself is
# dispatched, not announced. If the previous run listed it and ran at least
# SETTLE_SECONDS ago, that dispatch did not settle it: it is added once more
# as stuck-<kind>:<n>, which is announced, and dispatched again. If the
# previous run was more recent (a re-run the same day), it is left to the
# dispatch still under way. Writes <out>/now, every key, for the issue to
# record; <out>/new, the keys to announce; <out>/dispatch, the mainline pull
# requests to dispatch.
plan() {
	local out=$1 before=$2 before_at=${3:-0} settled=false
	need_names
	[ $((NOW - before_at)) -lt "$SETTLE_SECONDS" ] || settled=true
	sort -u "$before" >"$out/before.sorted"
	# A stuck finding stays stuck while it is listed, whenever this runs, so
	# a same-day run never drops it and it is never announced twice.
	awk -F'\t' -v OFS='\t' -v handled="$HANDLED" -v settled="$settled" '
		FILENAME == ARGV[1] { seen[$0] = 1; next }
		$1 ~ handled && ((settled == "true" && ($1 in seen)) || (("stuck-" $1) in seen)) {
			print "stuck-" $1, $2 " This was already dispatched the night before and has still not settled, so its runs need a look."
		}' "$out/before.sorted" "$out/findings" >"$out/stuck"
	cat "$out/stuck" >>"$out/findings"
	cut -f1 "$out/findings" | sort -u >"$out/now"
	comm -13 "$out/before.sorted" "$out/now" | { grep -vE "$HANDLED" || true; } >"$out/new"
	# Dispatch what the previous run did not, and again once it has had time
	# to settle, until it has been announced as stuck: then it waits for a
	# person.
	awk -F'\t' -v settled="$settled" '
		FILENAME == ARGV[1] { seen[$0] = 1; next }
		("stuck-" $1) in seen { next }
		settled == "true" || !($1 in seen) { print $2 }' \
		"$out/before.sorted" "$out/dispatch.keys" | sort -un >"$out/dispatch"
	rm -f "$out/before.sorted"
}

# marker <before>: reads the tracking issue's body on stdin, writes the keys
# its marker records to <before>, and prints when that run happened (0 when
# unknown, as for a marker written before it carried the time).
marker() {
	local before=$1 line keys at
	line=$(sed -n 's/.*<!-- lts-reconcile-keys:\([A-Za-z0-9+\/=]*\)\( at:\([0-9]*\)\)\{0,1\} -->.*/\1 \3/p' | head -n1)
	keys=${line%% *}
	at=${line#* }
	[[ $at =~ ^[0-9]+$ ]] || at=0
	if [ -n "$keys" ]; then base64 -d <<<"$keys" >"$before" 2>/dev/null || : >"$before"; else : >"$before"; fi
	echo "$at"
}

render() {
	local out=$1 run_url=$2 audit=${3:-}
	need_names
	section() { # section <title> <kind>...
		local title=$1 kind lines=
		shift
		# Each kind's lines on their own: $(...) drops the last newline, so
		# it is added back before the next kind's.
		for kind in "$@"; do
			lines+=$(awk -F'\t' -v k="$kind" 'index($1, k ":") == 1 { print $2 }' "$out/findings")$'\n'
		done
		lines=$(sed '/^$/d' <<<"$lines")
		[ -z "$lines" ] || printf '## %s\n\n%s\n\n' "$title" "$lines"
	}
	echo "<!-- lts-reconcile-keys:$(cut -f1 "$out/findings" | sort -u | base64 | tr -d '\n') at:$NOW -->"
	echo "Backports of \`$SOURCE\` fixes to \`$TARGET\` that are stuck and need a person. Updated nightly; this issue closes itself when the list is empty. [Run]($run_url)."
	echo
	section "Needs a decision" attention noreason approved closed unassigned
	section "Waiting for review" unreviewed
	section "Failing or conflicting" failing conflict
	section "Waiting for earlier backports" waiting
	section "Dispatched again without settling" stuck-unstarted stuck-unowned stuck-justified stuck-refreshing
	section "Being handled (dispatched tonight)" unstarted unowned justified refreshing
	if [ -n "$audit" ]; then
		echo "Commits that \`$TARGET\` lacks altogether are listed by the weekly audit: $audit."
	fi
}

case ${1:-} in
has-reason) has_reason ;;
marker) [ $# -eq 2 ] || { echo "usage: $0 marker <before>" >&2; exit 2; }; marker "$2" ;;
plan) [ $# -ge 3 ] && [ $# -le 4 ] || { echo "usage: $0 plan <out> <before> [<before epoch>]" >&2; exit 2; }; plan "$2" "$3" "${4:-0}" ;;
render) [ $# -ge 3 ] && [ $# -le 4 ] || { echo "usage: $0 render <out> <run url> [<audit url>]" >&2; exit 2; }; render "$2" "$3" "${4:-}" ;;
fetch) [ $# -eq 2 ] || { echo "usage: $0 fetch <dir>" >&2; exit 2; }; fetch "$2" ;;
classify) [ $# -eq 3 ] || { echo "usage: $0 classify <dir> <out>" >&2; exit 2; }; classify "$2" "$3" ;;
*) echo "usage: $0 fetch <dir> | classify <dir> <out> | plan <out> <before> | render <out> <run url> [<audit url>] | has-reason" >&2; exit 2 ;;
esac
