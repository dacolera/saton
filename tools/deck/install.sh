#!/bin/bash
# Puts Saton on a Steam Deck over SSH, in ~/saton of the Deck user:
#
#   tools/deck/install.sh --bios FILE [--deck USER@HOST] [--library USER@HOST:FOLDER]
#                         [--proxy COMMAND]
#
# --deck     where to log in (default deck@steamdeck.local; the key of this
#            computer has to be in the Deck's ~/.ssh/authorized_keys)
# --bios     the BIOS of your console, copied to ~/saton/bios.bin
# --library  a folder of discs on another computer, mounted read only over
#            SSHFS at ~/saton/library while the Deck user is logged in. The
#            Deck gets a key of its own for it (~/.ssh/saton_lib); the line
#            to add to that computer's ~/.ssh/authorized_keys is printed at
#            the end, limited to reading files over SFTP.
# --proxy    the SSH ProxyCommand the mount goes through, for a computer that
#            is not on the same network (for example "tailscale nc %h %p")
#
# Builds the Deck binary first (make deck). The disc goes to
# ~/saton/saton.sh as its only argument, which is what a front end runs.
set -e
root=$(cd "$(dirname "$0")/../.." && pwd)
deck=deck@steamdeck.local bios="" library="" proxy=none
while [ $# -gt 0 ]; do
    case "$1" in
        --deck) deck=$2; shift 2 ;;
        --bios) bios=$2; shift 2 ;;
        --library) library=$2; shift 2 ;;
        --proxy) proxy=$2; shift 2 ;;
        *) sed -n '2,20p' "$0"; exit 2 ;;
    esac
done
[ -f "$bios" ] || { echo "--bios FILE is needed" >&2; exit 2; }

make -C "$root" -s deck
ssh "$deck" 'mkdir -p ~/saton/library ~/saton/logs'
scp -q "$root/build/deck/saton" "$root/tools/deck/saton.sh" "$deck:saton/"
scp -q "$bios" "$deck:saton/bios.bin"
ssh "$deck" 'chmod +x ~/saton/saton ~/saton/saton.sh'
echo "Saton is in ~/saton on $deck; the command for a disc is ~/saton/saton.sh DISC"

[ -n "$library" ] || exit 0
printf 'LIBRARY=%s\nPROXY=%s\n' "$library" "$proxy" | ssh "$deck" 'cat > ~/saton/library.conf'
scp -q "$root/tools/deck/saton-library.service" "$deck:.config/systemd/user/" 2>/dev/null || {
    ssh "$deck" 'mkdir -p ~/.config/systemd/user'
    scp -q "$root/tools/deck/saton-library.service" "$deck:.config/systemd/user/"
}
key=$(ssh "$deck" 'test -f ~/.ssh/saton_lib || ssh-keygen -q -t ed25519 -N "" -C saton-deck-library -f ~/.ssh/saton_lib; cat ~/.ssh/saton_lib.pub')
ssh "$deck" 'systemctl --user daemon-reload; systemctl --user enable saton-library.service; systemctl --user restart saton-library.service'
echo
echo "On the computer with the discs, add this line to ~/.ssh/authorized_keys:"
echo "restrict,command=\"/usr/lib/openssh/sftp-server -R\" $key"
