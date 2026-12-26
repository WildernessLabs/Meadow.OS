#!/bin/bash
#
#   The Meadow CLI for one board: adds -s with that board's port.  tools/testrunner starts this as
#   its CLI, so that two runners can each use their own board.
#
exec meadow "$@" -s "${MEADOW_PORT:?MEADOW_PORT is not set}"
