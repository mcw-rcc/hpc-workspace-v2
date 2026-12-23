# bats file_tags=mcw
# MCW: event log (eventlogpath) with privileged tools: the DB user owns the log, users can neither
# read nor change it, and ws_expirer (root) and the tools can append to the same file
setup() {
    load 'test_helper/common-setup'
    _common_setup
    unset SLURM_JOB_ID WS_VIA
    events=/tmp/ws_events_test
    ws="sev$BATS_TEST_NUMBER"
    dbuid=$(sed -n 's/^dbuid: *//p' /etc/ws.conf)
    sudo cp -p /etc/ws.conf /etc/ws.conf.bats-save
    echo "eventlogpath: $events" | sudo tee -a /etc/ws.conf >/dev/null
    # group sys stands for the admins: not a group of the DB user or of the test user
    sudo rm -rf "$events"
    sudo install -d -m 2750 -o "$dbuid" -g sys "$events"
    export ASAN_OPTIONS=detect_leaks=0
}

teardown() {
    sudo mv /etc/ws.conf.bats-save /etc/ws.conf
    sudo rm -rf "$events"
}

log() { sudo sh -c "cat $events/*/*.jsonl"; }
actions() { log | sed 's/.*"action":"\([a-z]*\)".*/\1/' | paste -sd ' '; }
check_owner() {
    run sudo sh -c "stat -c '%u %G %a' $events/2* $events/*/*.jsonl"
    assert_line --index 0 "$dbuid sys 2750"
    assert_line --index 1 "$dbuid sys 640"
}

@test "events, privileged: all actions of a user" {
    umask 077
    ws_allocate -F ws1 "$ws" 5
    ws_allocate -F ws1 -x "$ws" 10
    ws_release -F ws1 "$ws"
    check_owner
    ws_allocate -F ws1 "$ws-new" 5
    # ws_restore wants a terminal, ws_restore_notest does not
    id=$(ws_restore_notest -l | grep -o "$USER-$ws-[0-9]*" | head -1)
    ws_restore_notest "$id" "$ws-new"
    ws_release -F ws1 --delete-data "$ws-new"
    assert_equal "$(actions)" "create extend release create restore release delete"
    run log
    assert_line --index 4 --regexp "\"owner\":\"$USER\",\"by\":\"$USER\",\"ws\":\"$ws\",\"id\":\"$id\",\"into\":\"$ws-new\""
}

@test "events, privileged: users can not read or change the log" {
    [ "$dbuid" = "$(id -u)" ] && skip "DB user is the test user"
    ws_allocate -F ws1 "$ws" 5
    ws_release -F ws1 "$ws"
    run ls "$events"
    assert_failure
    run sh -c "echo x >> $events/$(date +%Y-%m)/$(hostname -s).jsonl"
    assert_failure
}

@test "events, privileged: file created by ws_expirer as root is usable by the tools" {
    ws_allocate -F ws1 "$ws" 5
    sudo env PATH="$PATH" ASAN_OPTIONS=$ASAN_OPTIONS ws_editdb --not-kidding --add-time -7 "$ws"
    sudo sh -c "rm -rf $events/2*"
    sudo env PATH="$PATH" ASAN_OPTIONS=$ASAN_OPTIONS ws_expirer -c
    check_owner
    ws_allocate -F ws1 "$ws-2" 5
    ws_release -F ws1 "$ws-2"
    assert_equal "$(log | grep "\"$ws" | sed 's/.*"action":"\([a-z]*\)".*"by":"\([a-z]*\)".*/\1:\2/' | paste -sd ' ')" \
        "expire:root create:$USER release:$USER"
    check_owner
}
