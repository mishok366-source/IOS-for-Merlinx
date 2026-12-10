#!/var/jb/bin/sh
# Install .ipa files left in the phone's Downloads into the package manager's prefix, so that they
# appear on the home screen: /var/jb/Applications/<name>.app, registered with uicache.
#
# Only decrypted .ipa files can run on this port. App Store downloads are FairPlay-encrypted and
# there is no FairPlay here (no SEP, no Apple ID): a decrypted (or "cracked") .ipa is what works.
# The kernel's AMFI is a stub, so the bundle's own signature is not looked at.
#
# Read from /var/ipa (where a file put on the data volume from recovery lands: /mnt/ipa when the
# iosdata partition is mounted there), /var/mobile/Downloads, /var/mobile/Media/Downloads and
# /var/jb/ipa; a file that went in is renamed .installed so that a reboot does not install it again.
# tools/mk-jb.sh installs this as /var/jb/usr/local/bin/ipa-install; com.redwood.ipa runs it every
# minute.
PATH=/var/jb/usr/bin:/var/jb/bin:/var/jb/usr/sbin:/var/jb/sbin:/usr/bin:/bin:/usr/sbin:/sbin
export PATH

LOG=/var/jb/var/log/ipa-install.log
mkdir -p /var/jb/var/log /var/jb/tmp /var/ipa 2>/dev/null || exit 0

say() {
	echo "$(date '+%Y-%m-%d %H:%M:%S') $*" >> "$LOG"
}

install_one() {
	ipa=$1
	work=/var/jb/tmp/ipa.$$
	found=0

	say "installing ${ipa##*/}"
	rm -rf "$work"
	mkdir -p "$work" || return 1
	if ! unzip -q -o "$ipa" -d "$work"; then
		say "  not a zip archive, or a broken download"
		rm -rf "$work"
		return 1
	fi
	for app in "$work"/Payload/*.app; do
		[ -d "$app" ] || continue
		found=1
		name=${app##*/}
		rm -rf "/var/jb/Applications/$name"
		if ! cp -a "$app" "/var/jb/Applications/$name"; then
			say "  $name: could not be copied"
			continue
		fi
		chown -R 0:0 "/var/jb/Applications/$name" 2>/dev/null
		chmod -R a+rX "/var/jb/Applications/$name" 2>/dev/null
		# the bundle's program: the files at its top, beside the .app's own subdirectories
		for f in "/var/jb/Applications/$name"/*; do
			[ -f "$f" ] && chmod 0755 "$f"
		done
		# LaunchServices may still be busy right after SpringBoard: try for half a minute
		try=1
		while [ "$try" -le 6 ]; do
			if uicache -p "/var/jb/Applications/$name" >>"$LOG" 2>&1; then
				say "  $name installed, try $try"
				break
			fi
			try=$((try + 1))
			sleep 5
		done
		[ "$try" -le 6 ] || say "  $name: uicache could not register it"
	done
	rm -rf "$work"
	if [ "$found" != 1 ]; then
		say "  no Payload/*.app in it"
		return 1
	fi
	return 0
}

for dir in /var/ipa /var/mobile/Downloads /var/mobile/Media/Downloads /var/jb/ipa; do
	[ -d "$dir" ] || continue
	for ipa in "$dir"/*.ipa; do
		[ -f "$ipa" ] || continue
		if install_one "$ipa"; then
			mv "$ipa" "$ipa.installed" 2>/dev/null
		fi
	done
done
exit 0
