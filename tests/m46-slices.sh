#!/usr/bin/env bash
set -Eeuo pipefail
source "$(dirname "$0")/load-test.bash"
printf '%s\n' '[Unit]' Description=Users Before=slices.target '[Slice]' >user.slice
printf '%s\n' '[Unit]' Description=Empty '[Slice]' >t9.slice
printf '%s\n' '[Service]' 'Slice=user-%i.slice' 'ExecStart=/bin/sleep 60' >worker@.service
ln -s /dev/null masked.slice
boot
prop() { sc show "$1" -p "$2" --value; }
sc start t9.slice
[[ $(prop t9.slice SubState) == active ]]
sc restart t9.slice
sc stop t9.slice
[[ $(prop t9.slice ActiveState) == inactive ]]
sc start worker@0
for u in user-0.slice user.slice -.slice; do
    sc is-active --quiet -- "$u"
done
[[ $(prop worker@0.service Slice) == user-0.slice ]]
[[ $(prop worker@0.service ControlGroup) == /user.slice/user-0.slice/worker@0.service ]]
[[ $(prop user.slice SliceOf) == *user-0.slice* ]]
[[ $(prop user-0.slice SliceOf) == *worker@0.service* ]]
[[ $(prop user-0.slice Slice) == user.slice ]]
[[ $(prop user.slice Slice) == -.slice ]]
[[ $(bc GetUnitProcesses s user.slice) == *"/user.slice/user-0.slice/worker@0.service"* ]]
kill -KILL "$mgr"
wait "$mgr" || :
boot
sc is-active --quiet user-0.slice
sc daemon-reload
sc stop user.slice
idle
[[ $(prop worker@0.service ActiveState) == inactive ]]
[[ $(prop user-0.slice ActiveState) == inactive ]]
if sc start masked.slice; then exit 1; fi
systemd-run --unit=extra --slice=team-blue.slice /bin/sleep 60
[[ $(prop extra.service Slice) == team-blue.slice ]]
sc is-active --quiet team.slice
sc stop team.slice
idle
if bc EnableUnitFiles asbb 1 missing.slice false false; then exit 1; fi
bc ListJobs >/dev/null
