# Instrument-cluster guidance

The settings page offers Off, Ford and GAL + AA. The selection is saved in
`<usb>/maps/syncosm.cfg` as `cluster_mode = 0/1/2` and takes effect immediately.
The installed configuration supplies the default when no USB override exists.

Ford sends navigation messages to VS_CLUSTER_PROXY using 0x5002. GAL sends
guidance to GalManager using 0x3018. Both use the route computed by SyncOSM.
GAL also attempts a temporary Android Auto projection-navigation status for
hybrid clusters. This does not start Android Auto or CarPlay.

The projection override is restricted to the two MM_ProjectionService binary
layouts identified in the reference project. Other builds, including an
unverified 26075, send GAL guidance without the override. The settings page
reports this condition during guidance. The log records the binary size,
POSIX checksum and exported symbol when the layout is unknown. Establishing
support for a new build requires verifying the status field layout on that
build. A checksum alone does not establish the layout.

Guidance stops when the route is cancelled, the GPS fix becomes stale, or the
car is too far from the route. The worker attempts to clear the cluster and
restore the projection status on normal shutdown. A forced process termination
or blocked IPC can leave stale display state until SYNC restarts.

Test while parked first, with Ford's own route guidance stopped. Try Ford,
then GAL + AA. Check `<usb>/maps/syncosm-cluster.log` for each sent message,
its return code, turn distance, symbol, street and destination details.
The cluster log is written only when `log = 1`. It rotates at
4 MB, keeping `syncosm-cluster.log.1` as the previous generation.
Street and destination names can reveal location information.
Test cancellation and switching to Off before driving.
Queue acceptance does not confirm that the physical cluster displayed a message.
Avoid simultaneous Ford and SyncOSM guidance because both can update the cluster.

The symbol mapping and message layouts are adapted from EliAnt's
sync3-carplay-cluster.
Roundabout direction is estimated from the exit number for a conventional
four-arm layout. The current implementation assumes right-hand traffic.

The host encoding test can be built with
`gcc -std=gnu99 -Wall -Wextra -Werror -I src src/test/cluster_test.c -pthread -lm -o cluster_test`.
It uses a fake message sender and does not test a vehicle.
