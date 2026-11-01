#!/bin/sh
# Makes the test CA and server certificates for test/ok/tls.pmr and https.pmr. Test keys only, never trusted
# anywhere else. Run from this folder; valid until 2125 (the expired one ended in 2001).
set -e
openssl ecparam -name prime256v1 -genkey -noout -out ca_key.pem
openssl req -x509 -new -key ca_key.pem -subj "/CN=pomarlang test CA" -not_before 20250101000000Z -not_after 21250101000000Z \
	-addext "basicConstraints=critical,CA:TRUE" -addext "keyUsage=critical,keyCertSign,cRLSign" -out ca.pem
leaf() { # name key-file cert-file not_after not_before [subjectAltName]
	openssl req -new -key "$2" -subj "/CN=$1" -out leaf.csr
	printf 'subjectAltName=%s\nbasicConstraints=CA:FALSE\nkeyUsage=critical,digitalSignature,keyEncipherment\nextendedKeyUsage=serverAuth\n' "${6:-DNS:$1}" > leaf.ext
	openssl x509 -req -in leaf.csr -CA ca.pem -CAkey ca_key.pem -set_serial "0x$(openssl rand -hex 8)" \
		-not_before "$5" -not_after "$4" -extfile leaf.ext -out "$3"
	rm leaf.csr leaf.ext
}
openssl ecparam -name prime256v1 -genkey -noout -out ec_key.pem
leaf localhost ec_key.pem ec_cert.pem 21250101000000Z 20250101000000Z
openssl genpkey -algorithm RSA -pkeyopt rsa_keygen_bits:2048 -out rsa_key.pem
leaf localhost rsa_key.pem rsa_cert.pem 21250101000000Z 20250101000000Z
leaf other.test ec_key.pem other_cert.pem 21250101000000Z 20250101000000Z
leaf localhost ec_key.pem expired_cert.pem 20010101000000Z 20000101000000Z
leaf 127.0.0.1 ec_key.pem ip_cert.pem 21250101000000Z 20250101000000Z "IP:127.0.0.1,IP:::1"
rm ca_key.pem
