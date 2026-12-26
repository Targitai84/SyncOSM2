#!/bin/sh
# Installs SyncOSM @VERSION@ into the Custom Apps menu, from a USB stick. Written by synkit3.
# Needs FMods Tools 3.0 or newer and the Custom Apps Loader on the unit.
PATH=/fs/rwdata/dev:$PATH
HERE=$(cd "$(dirname "$0")" && pwd)
MENU=/fs/mp/fordhmi/qml/hmicustomapps/apps.json
DIR=/fs/mp/fordhmi/qml/hmicustomapps/apps/Targ1ta1/syncosm
FILE=Targ1ta1/syncosm/SyncOSM.qml
LOG=/tmp/synkit-install.txt

show() { echo "$1" > /fs/tmpfs/status; echo "$1" >> $LOG; sleep ${2:-1}; }
finish() {                                                   # the unit restarts once the stick is out
    cp $LOG "$HERE/../install-log.txt" 2>/dev/null; sync
    while [ -e /fs/usb0 ]; do sleep 1; done
    show REBOOT 3
    exit $1
}
refuse() {                                                   # before anything was changed: only a message
    echo "$1" > /tmp/popup.txt; echo "$1" >> $LOG
    utserviceutility popup /tmp/popup.txt
    cp $LOG "$HERE/../install-log.txt" 2>/dev/null; sync
    exit 1
}
undo() { rm -rf $DIR; remount_ro.sh; show "ERROR $1"; finish 1; }

echo "SyncOSM @VERSION@" > $LOG
[ -x /fs/mp/apps/fmods/qml2shell ] && [ -x /fs/rwdata/dev/jq ] || refuse "Please install FMods Tools 3.0 or newer first."
grep -q CUSTOM_APPS_LOADER /fs/mp/etc/installed_mods.txt && [ -f $MENU ] || refuse "Please install the Custom Apps Loader first."

for n in 1 2 3; do cp "$HERE/installer.png" /tmp/image$n.png; done   # the picture on the installation screen
instutility &
sleep 2
show "DEV SyncOSM @VERSION@ - Targ1ta1" 2
show "PROGRESS 10"
show "Preparing..."
sh "$HERE/app/uninstall.sh"                                  # an older version may be running
remount_rw.sh
sleep 1

show "PROGRESS 30"
show "Copying the app..."
rm -rf $DIR
mkdir -p $DIR || undo "The app folder could not be made."
cp -R "$HERE/app/"* $DIR/ >> $LOG 2>&1 || undo "The app could not be copied. Is there enough room?"
cmp "$HERE/app/syncosm" $DIR/syncosm >> $LOG 2>&1 || undo "The app was not copied correctly."
mkdir -p /fs/rwdata/fmods/apps/syncosm && chmod 777 /fs/rwdata/fmods/apps/syncosm
chmod 755 $DIR/syncosm $DIR/run.sh $DIR/uninstall.sh

show "PROGRESS 70"
show "Adding it to the menu..."
jq --arg file "$FILE" --arg name "SyncOSM" --arg icon "Targ1ta1/syncosm/Icon" --arg version "@VERSION@" \
   '.apps |= (map(select(.appFile != $file and .appName != $name)) + [{"appId": "com.targ1ta1.syncosm", "appName": $name, "appFile": $file, "appIcon": $icon, "appVersion": $version, "appHideTitle": true}])' \
   $MENU > /tmp/synkit-apps.json 2>> $LOG && [ -s /tmp/synkit-apps.json ] || undo "The menu could not be changed."
cp /tmp/synkit-apps.json $MENU.new && mv $MENU.new $MENU || undo "The menu could not be saved."
rm -f /tmp/synkit-apps.json

show "PROGRESS 90"
remount_ro.sh
sync
show "PROGRESS 100"
show "Installed. Please remove the USB stick to restart the unit."
finish 0
