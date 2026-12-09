#!/bin/bash
# Stand-in for ssh in one-host tests of the multi-host launchers (NCL_SSH=scripts/fake_ssh.sh):
# fake_ssh.sh HOST CMD runs CMD here with bash. As under sshd, CMD reads its stdin
# from a pipe that closes when the caller's end does; the device is not flock'ed (all
# "hosts" share this one).
exec 3<&0
env NCL_DEVICE_NOLOCK=1 bash -c "$2" < <(exec cat <&3)
