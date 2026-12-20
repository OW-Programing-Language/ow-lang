#!/bin/bash
# Builds and runs the smoke tests of the optional runtime parts against real servers.
# optional_smoke.sh amqp|mongo|voice [sanitizer]   Needs rabbitmq-server and socat, or mongod.
# Voice has no server to install; VoicePeer.ow is the other side.
set -eu
part=$1; san=${2:-address,undefined}; here=$(cd "$(dirname "$0")" && pwd); work=$(mktemp -d)
case $part in amqp) lib=librabbitmq ;; mongo) lib=${MONGOC:-libmongoc-1.0} ;; voice) lib=libsodium ;; *) echo "amqp, mongo or voice"; exit 2 ;; esac
java -jar "$here/../target/OwIDE.jar" llvm "$here/${part}_smoke.ow" "$work/smoke.ll"
clang -std=gnu11 -g -O1 -Wall -Wextra -Werror -Wno-override-module -fsanitize="$san" "$work/smoke.ll" \
  "$here"/ow_runtime{,_data,_net}.c "$here"/ow_runtime_"$part"*.c "$here"/ow_system*.c \
  $(pkg-config --cflags --libs yaml-0.1 libcurl openssl sqlite3 json-c libpcre2-8 $lib) -lm -lpthread -o "$work/smoke"
cd "$work"
if [ "$part" = voice ]; then timeout 120 ./smoke; exit; fi
if [ "$part" = mongo ]; then
  mkdir db; mongod --dbpath db --port 27099 --bind_ip 127.0.0.1 >mongod.log 2>&1 & server=$!
  trap 'kill $server' EXIT
  timeout 120 ./smoke mongodb://127.0.0.1:27099
  exit
fi
openssl req -x509 -newkey rsa:2048 -nodes -keyout ca.key -out ca.pem -days 2 -subj /CN=smoke-ca 2>/dev/null
openssl req -newkey rsa:2048 -nodes -keyout key.pem -out csr.pem -subj /CN=localhost 2>/dev/null
openssl x509 -req -in csr.pem -CA ca.pem -CAkey ca.key -CAcreateserial -days 2 -out cert.pem -extfile <(echo subjectAltName=DNS:localhost) 2>/dev/null
chmod -R a+rX "$work"
cat >rabbitmq.conf <<CONF
listeners.tcp.default = 5672
listeners.ssl.default = 5671
ssl_options.certfile = $work/cert.pem
ssl_options.keyfile = $work/key.pem
CONF
chmod a+r rabbitmq.conf
RABBITMQ_CONFIG_FILE=$work/rabbitmq.conf rabbitmq-server >rabbitmq.log 2>&1 &
trap 'rabbitmqctl -q stop >/dev/null 2>&1' EXIT
for _ in $(seq 60); do rabbitmqctl -q await_startup >/dev/null 2>&1 && break; sleep 1; done
timeout 120 ./smoke amqp://guest:guest@127.0.0.1:5672/ "amqps://guest:guest@localhost:5671/?cacertfile=$work/ca.pem"
