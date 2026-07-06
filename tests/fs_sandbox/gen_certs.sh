#!/bin/bash
set -e
mkdir -p /tmp/dm_fs/certs
openssl req -new -x509 -days 3650 -nodes -newkey rsa:2048 \
  -keyout /tmp/dm_fs/certs/key.pem -out /tmp/dm_fs/certs/cert.pem \
  -subj "/CN=fs.mmtel.test"
