#!/bin/sh
# The menu runs this before it deletes the app.
sh "$(dirname "$0")/run.sh" stop > /dev/null 2>&1
exit 0
