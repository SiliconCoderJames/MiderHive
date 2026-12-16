# Test-only TLS certificate

`localhost.pem` / `localhost-key.pem` are a self-signed test pair for
`127.0.0.1`, used only by `test_llm_transport_tls` to exercise the Linux
cpp-httplib + OpenSSL transport without touching the network or a real CA.

Never use this key for anything else. Regenerate with:

```sh
openssl req -x509 -newkey rsa:2048 -sha256 -days 3650 -nodes \
  -keyout tests/certs/localhost-key.pem \
  -out tests/certs/localhost.pem \
  -subj "/CN=127.0.0.1" \
  -addext "subjectAltName=IP:127.0.0.1"
```
