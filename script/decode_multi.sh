#!/bin/bash

SCRIPT_NAME=~/spadi/nestdaq_old_type_decoder/script/decode_slice.sh

if [ $# != 2 ]; then
  echo ./shell [start run ID] [end run ID]
  exit
fi
start_id=$1
end_id=$2

for ((i = start_id; i <= end_id; i++)); do
  $SCRIPT_NAME $i
done
