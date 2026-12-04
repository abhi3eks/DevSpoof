[ "$ARCH" = "arm64" ] || abort "! arm64 only"
mkdir -p /data/adb/devspoof
[ -f /data/adb/devspoof/spoof.tsv ] || : > /data/adb/devspoof/spoof.tsv
set_perm_recursive $MODPATH/webroot 0 0 0755 0644
ui_print "- Open DevSpoof from the manager's module list (WebUI)"
