#!/bin/sh
# Generate the synthetic certificates the TLS tests use, into the folder
# given as the first argument.  They are made at test time and never
# committed, so no private key ever enters the repository.  Nothing here
# is a real identity: a throwaway CA, a server certificate it signed for
# localhost and 127.0.0.1, one it signed for another name, and a
# self-signed one.  Valid for a century so the suite never expires.
set -eu
out=${1:?usage: make-fixtures.sh OUTPUT-DIR}
mkdir -p "$out"
cd "$out"
days=36500
key() { openssl genpkey -algorithm EC -pkeyopt ec_paramgen_curve:P-256 -out "$1" 2>/dev/null; }

key ca.key
openssl req -x509 -new -key ca.key -sha256 -days $days \
    -subj "/CN=kilix-rtsp test CA" -out ca.pem

signed() {
    key "$1.key"
    openssl req -new -key "$1.key" -subj "/CN=$2" -out "$1.csr"
    printf 'subjectAltName=%s\nbasicConstraints=CA:FALSE\n' "$3" > "$1.ext"
    openssl x509 -req -in "$1.csr" -CA ca.pem -CAkey ca.key -CAcreateserial \
        -sha256 -days $days -extfile "$1.ext" -out "$1.pem" 2>/dev/null
    rm -f "$1.csr" "$1.ext"
}
signed good localhost "DNS:localhost,IP:127.0.0.1"
signed wronghost other.invalid "DNS:other.invalid"

key self.key
openssl req -x509 -new -key self.key -sha256 -days $days -subj "/CN=localhost" \
    -addext "subjectAltName=DNS:localhost,IP:127.0.0.1" -out self.pem
rm -f ca.srl
