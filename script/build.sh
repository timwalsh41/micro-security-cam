#!/bin/zsh
source ~/.platformio/penv/bin/activate
pio run -e seeed_xiao_esp32s3 -t compiledb
