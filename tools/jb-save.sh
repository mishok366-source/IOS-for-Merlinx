#!/var/jb/bin/sh
# Save the package manager's writable prefix to the phone's data volume, so that Sileo's packages,
# its own database and applications' bundles survive a reboot: the prefix itself is grafted onto a
# memory filesystem at /var/jb (where LaunchServices registers applications from), and init lays a
# copy from here over that graft at the next boot (userland/src/init.c, mount_writable).
#
# Run by com.redwood.jbsave every two minutes, by apt's DPkg::Post-Invoke after every install, and
# by hand. tools/mk-jb.sh installs it as /var/jb/usr/local/bin/jb-save.
SRC=/private/preboot/jb-rw/procursus
STORE=/private/var/jb-store

[ -d "$SRC" ] || exit 0

# one save at a time: the apt hook and the job's own run can meet
if ! mkdir /private/var/jb-store.lock 2>/dev/null; then
	# a lock left by a save that was cut short is taken over after ten minutes
	find /private/var/jb-store.lock -maxdepth 0 -mmin +10 -exec rm -rf {} + 2>/dev/null
	mkdir /private/var/jb-store.lock 2>/dev/null || exit 0
fi
trap 'rmdir /private/var/jb-store.lock 2>/dev/null' EXIT

mkdir -p "$STORE" /var/jb/var/log 2>/dev/null || exit 0

# rsync (preinstalled) copies what changed and removes what a package took away; cp is the
# fallback for a prefix built without it.
if [ -x /var/jb/usr/bin/rsync ]; then
	/var/jb/usr/bin/rsync -a --delete --exclude .redwood-graft "$SRC/" "$STORE/" >>/var/jb/var/log/jb-save.log 2>&1 ||
		exit 1
else
	/var/jb/bin/cp -a -u "$SRC/." "$STORE/" >>/var/jb/var/log/jb-save.log 2>&1 || exit 1
fi

# Complete only now: init restores a store without this marker as nothing at all.
: > "$STORE/.redwood-graft"
exit 0
