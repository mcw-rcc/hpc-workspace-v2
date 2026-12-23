# bats file_tags=mcw
# MCW: event log (eventlogpath), user mode
setup() {
    load 'test_helper/common-setup'
    _common_setup
    unset SLURM_JOB_ID WS_VIA
    events=$BATS_TEST_TMPDIR/events
    conf=$BATS_TEST_TMPDIR/ws.conf
    mkdir -m 750 "$events"
    { cat bats/ws.conf; echo "eventlogpath: $events"; } > "$conf"
    ws="ev$BATS_TEST_NUMBER"
}

log() { cat "$events"/*/*.jsonl; }
actions() { log | sed 's/.*"action":"\([a-z]*\)".*/\1/' | paste -sd ' '; }

@test "events: nothing is written without eventlogpath" {
    run ws_allocate --config bats/ws.conf -F ws1 "$ws" 1
    assert_success
    ws_release --config bats/ws.conf -F ws1 "$ws"
    run ls -A "$events"
    assert_output ""
}

@test "events: create, extend, release, in one file per month and host" {
    ws_allocate --config "$conf" -F ws1 "$ws" 5
    ws_allocate --config "$conf" -F ws1 -x "$ws" 10
    ws_release --config "$conf" -F ws1 "$ws"
    assert_equal "$(actions)" "create extend release"
    assert_file_exists "$events/$(date +%Y-%m)/$(hostname -s).jsonl"
    assert_equal "$(stat -c %a "$events"/*/*.jsonl)" 640
    assert_equal "$(stat -c %a "$events"/2*)" 750
    run log
    assert_line --index 0 --regexp "\"fs\":\"ws1\",\"owner\":\"$USER\",\"by\":\"$USER\",\"ws\":\"$ws\",\"expires\":\"[0-9T:+-]+\",\"ext_left\":3,"
    assert_line --index 1 --partial '"ext_left":2,'
    assert_line --index 2 --regexp "\"ws\":\"$ws\",\"id\":\"$USER-$ws-[0-9]+\""
}

@test "events: reuse, failures and changes of settings are not events" {
    ws_allocate --config "$conf" -F ws1 "$ws" 5
    ws_allocate --config "$conf" -F ws1 "$ws" 5
    ws_allocate --config "$conf" -F ws1 -x -c comment "$ws" 0
    run ws_release --config "$conf" -F ws1 "$ws-not-there"
    assert_failure
    run ws_allocate --config "$conf" -F ws1 -x "$ws-not-there" 5
    assert_failure
    assert_equal "$(actions)" "create"
    ws_release --config "$conf" -F ws1 "$ws"
}

@test "events: release with --delete-data" {
    ws_allocate --config "$conf" -F ws1 "$ws" 5
    ws_release --config "$conf" -F ws1 --delete-data "$ws"
    assert_equal "$(actions)" "create release delete"
}

@test "events: expire and delete by ws_expirer, not in a dry run" {
    ws_allocate --config "$conf" -F ws1 "$ws" 1
    ws_editdb --config "$conf" --not-kidding --add-time -3 "$ws"
    ws_expirer --config "$conf"
    assert_equal "$(actions)" "create"
    ws_expirer --config "$conf" -c
    run log
    assert_line --regexp "\"action\":\"expire\",.*\"ws\":\"$ws\",\"id\":\"$USER-$ws-[0-9]+\""
}

@test "events: delete of a released workspace by ws_expirer" {
    ws_allocate --config "$conf" -F ws1 "$ws" 5
    ws_release --config "$conf" -F ws1 "$ws"
    ws_expirer --config "$conf" -c --forcedeletereleased
    run bash -c "cat '$events'/*/*.jsonl | grep '\"$ws\"'"
    assert_line --index 2 --regexp "\"action\":\"delete\",.*\"ws\":\"$ws\",\"id\":\"$USER-$ws-[0-9]+\""
}

@test "events: SLURM_JOB_ID and WS_VIA" {
    SLURM_JOB_ID=4711 WS_VIA=dashboard ws_allocate --config "$conf" -F ws1 "$ws" 5
    ws_release --config "$conf" -F ws1 "$ws"
    run log
    assert_line --index 0 --partial '"job":"4711","via":"dashboard"}'
    refute_line --index 1 --partial '"job"'
}

@test "events: parallel commands do not mix lines" {
    for i in $(seq 20); do ws_allocate --config "$conf" -F ws1 "$ws-$i" 5 & done
    wait
    for i in $(seq 20); do ws_release --config "$conf" -F ws1 "$ws-$i" & done
    wait
    assert_equal "$(log | wc -l)" 40
    assert_equal "$(log | grep -cE '^\{"ts":"[^{}]*"via":"cli"\}$')" 40
}

@test "events: a broken event log never fails or disturbs the command" {
    # missing directory
    echo "eventlogpath: $BATS_TEST_TMPDIR/missing" >> "$BATS_TEST_TMPDIR/extra"
    { cat bats/ws.conf; cat "$BATS_TEST_TMPDIR/extra"; } > "$BATS_TEST_TMPDIR/missing.conf"
    run ws_allocate --config "$BATS_TEST_TMPDIR/missing.conf" -F ws1 "$ws" 5
    assert_success
    refute_output --partial "event"
    run ws_release --config "$BATS_TEST_TMPDIR/missing.conf" -F ws1 "$ws"
    assert_success
    # a symlink and a fifo in place of the file: not followed, not blocking
    month=$events/$(date +%Y-%m)
    mkdir -p "$month"
    ln -s "$BATS_TEST_TMPDIR/target" "$month/$(hostname -s).jsonl"
    run ws_allocate --config "$conf" -F ws1 "$ws" 5
    assert_success
    assert_not_exists "$BATS_TEST_TMPDIR/target"
    rm "$month/$(hostname -s).jsonl"
    mkfifo "$month/$(hostname -s).jsonl"
    run timeout 20 ws_release --config "$conf" -F ws1 "$ws"
    assert_success
}

@test "events: a small file size limit does not kill the command" {
    ws_allocate --config "$conf" -F ws1 "$ws" 5
    dd if=/dev/zero of="$(echo "$events"/*/*.jsonl)" bs=1024 count=64 status=none
    run bash -c "ulimit -f 32; ws_release --config '$conf' -F ws1 '$ws'"
    assert_success
    assert_output --partial "released"
}

@test "events: ws_validate_config reports the directory" {
    run ws_validate_config --config "$conf"
    assert_output --partial "eventlogpath: $events"
    { cat bats/ws.conf; echo "eventlogpath: $BATS_TEST_TMPDIR/missing"; } > "$BATS_TEST_TMPDIR/missing.conf"
    run ws_validate_config --config "$BATS_TEST_TMPDIR/missing.conf"
    assert_output --partial "no events will be recorded"
}
