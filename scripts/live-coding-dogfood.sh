#!/bin/sh
set -u
umask 077

enabled="${AVA_LIVE_PROVIDER_SMOKE:-}"
if [ "$enabled" != "1" ] && [ "$enabled" != "true" ] && [ "$enabled" != "TRUE" ] && [ "$enabled" != "yes" ] && [ "$enabled" != "on" ]; then
  echo "classification=skipped/not opted in"
  echo "set AVA_LIVE_PROVIDER_SMOKE=1 and one provider credential to run the live coding dogfood"
  exit 77
fi

script_dir=$(CDPATH= cd "$(dirname "$0")" 2>/dev/null && pwd) || exit 1
. "$script_dir/live-provider-selection.sh" || exit 1
select_first_live_provider

if [ -z "$provider" ]; then
  echo "classification=skipped/no credential"
  echo "no supported provider credential environment variables are set"
  exit 77
fi

AVA_EXE="${AVA_EXE:-./build/ava}"
case "$AVA_EXE" in
  /*) ;;
  *) AVA_EXE="$PWD/$AVA_EXE" ;;
esac
if [ ! -x "$AVA_EXE" ]; then
  echo "classification=AVA regression"
  echo "ava executable is not runnable: $AVA_EXE"
  exit 1
fi

. "$script_dir/live-smoke-common.sh" || exit 1
init_live_smoke "live coding dogfood" "ava-live-coding-dogfood" "${AVA_LIVE_CODING_DOGFOOD_ROOT:-}" \
  AVA_LIVE_CODING_DOGFOOD_KEEP "${AVA_LIVE_CODING_DOGFOOD_KEEP:-}"
target_file="$workspace/src/task.txt"

mkdir -p "$workspace/src" "$workspace/.ava/skills/coding-smoke" "$home_dir" "$config_dir/ava" "$state_dir/ava" "$data_dir" ||
  live_smoke_error "cannot create workspace"
marker="AVA_LIVE_CODING_DONE_4172"
printf '%s\n' "# Live Coding Dogfood" "" "status: TODO" > "$target_file" ||
  live_smoke_error "cannot write fixture"
printf '%s\n' "live coding dogfood context" > "$workspace/AGENTS.md" ||
  live_smoke_error "cannot write context"
cat > "$workspace/.ava/skills/coding-smoke/SKILL.md" <<'EOF' || live_smoke_error "cannot write skill"
---
name: coding-smoke
description: Verify a coding edit by reading context, changing the requested file, and reporting only the marker.
---
Use this skill for live coding dogfood. Read the target file first, make the smallest exact edit requested by the user, and report only the requested marker.
EOF

workspace_json=$(json_escape "$workspace") || live_smoke_error "cannot encode workspace"
cat > "$state_dir/ava/project-trust.json" <<EOF || live_smoke_error "cannot write project trust"
{"schema_version":1,"decisions":[{"path":"$workspace_json","trusted":true}]}
EOF

provider_json=$(json_escape "$provider") || live_smoke_error "cannot encode provider"
model_json=$(json_escape "$model") || live_smoke_error "cannot encode model"
cat > "$config_dir/ava/models.json" <<EOF || live_smoke_error "cannot write model config"
{"default_provider":"$provider_json","default_model":"$model_json","models":[{"provider":"$provider_json","id":"$model_json","family":"live-coding-dogfood","context_window_tokens":8192,"max_output_tokens":2048,"supports_tools":true,"supports_streaming":false,"supports_reasoning":false,"reports_usage":true}]}
EOF

command -v python3 >/dev/null 2>&1 || live_smoke_error "python3 is required to read RPC JSONL"
start_live_rpc

printf '%s\n' "{\"id\":\"prompt\",\"type\":\"prompt\",\"protocol_version\":1,\"message\":\"Use the skill tool to load coding-smoke. Then use read_file to inspect src/task.txt. Then use apply_patch or edit_file to replace the line status: TODO with status: $marker. Do not use bash or network tools. Reply with exactly $marker and no other text.\"}" >&3

i=0
rpc_offset=0
rpc_observed_size=0
while :; do
  rpc_size=$(wc -c < "$rpc_out")
  if [ "$rpc_size" -ne "$rpc_observed_size" ]; then
    rpc_observed_size=$rpc_size
    rpc_update=$(python3 "$script_dir/live-dogfood-evidence.py" poll coding \
      "$rpc_out" "$rpc_offset" "$replied_ids" "$combined_error") ||
      { printf '%s\n' "$rpc_update"; exit 1; }
    set -- $rpc_update
    rpc_offset=$1
    rpc_prompt_status=$2
    [ "$rpc_prompt_status" = "waiting" ] || break
  fi
  if ! kill -0 "$ava_pid" 2>/dev/null; then
    cat "$rpc_out" "$rpc_err" > "$combined_error" 2>/dev/null || true
    classify_failure "$combined_error"
    echo "$label live coding dogfood exited before final assistant response"
    cat "$rpc_err" >&2 2>/dev/null || true
    print_evidence_note
    exit 1
  fi
  i=$((i + 1))
  if [ "$i" -gt 3600 ]; then
    cat "$rpc_out" "$rpc_err" > "$combined_error" 2>/dev/null || true
    classify_failure "$combined_error"
    echo "$label live coding dogfood timed out waiting for final assistant response"
    print_evidence_note
    exit 1
  fi
  sleep 0.05
done

if [ "$rpc_prompt_status" != "failed" ]; then
  printf '%s\n' '{"id":"stats-after","type":"get_session_stats"}' >&3
  printf '%s\n' '{"id":"validate-after","type":"validate_session"}' >&3
  printf '%s\n' '{"id":"messages-after","type":"get_messages"}' >&3
fi
finish_live_rpc

if [ "$rpc_prompt_status" = "failed" ] || [ "$ava_status" -ne 0 ]; then
  if [ "$rpc_prompt_status" = "failed" ]; then
    cat "$rpc_err" >> "$combined_error" 2>/dev/null || true
  else
    cat "$rpc_out" "$rpc_err" > "$combined_error" 2>/dev/null || true
  fi
  classify_failure "$combined_error"
  if [ "$ava_status" -eq 0 ]; then
    echo "$label live coding dogfood prompt RPC failed"
    ava_status=1
  else
    echo "$label live coding dogfood ava --rpc exited with $ava_status"
  fi
  cat "$rpc_err" >&2 2>/dev/null || true
  print_evidence_note
  exit "$ava_status"
fi

if ! grep -qx "status: $marker" "$target_file"; then
  echo "classification=provider-behavior/inconclusive"
  echo "$label returned but did not persist the requested edit"
  print_evidence_note
  exit 2
fi

python3 "$script_dir/live-dogfood-evidence.py" check coding "$rpc_out" "$marker" "$state_dir/ava/sessions" ||
  { evidence_status=$?; print_evidence_note; exit "$evidence_status"; }

echo "classification=passed"
echo "provider=$provider model=$model"
print_evidence_note
