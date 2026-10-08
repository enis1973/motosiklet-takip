#pragma once

#include <cstddef>

// ---------------------------------------------------------------------------
// Root CA for the certificate-verified HTTPS test (TLS context 1).
//
// ISRG Root X2 (Let's Encrypt) -- taken from the OFFICIAL CA source:
//   https://letsencrypt.org/certs/isrg-root-x2.pem
// SHA-1 fingerprint: BDB1B93CD5978D45C6261455F8DB95C75AD153AF
//
// This is the REAL trust anchor of motosiklet-takip.duckdns.org, verified by
// inspecting the live chain (2026-10-08):
//   leaf CN=motosiklet-takip.duckdns.org  (ECDSA, sha384ECDSA)
//     <- CN=YE1, O=Let's Encrypt
//     <- CN=Root YE, O=ISRG
//     <- CN=ISRG Root X2, O=Internet Security Research Group (self-signed)
// It is NOT ISRG Root X1 and must never be assumed to be X1.
//
// The PEM is embedded VERBATIM (LF line endings, trailing newline preserved).
// kIsrgRootX2PemLen is the EXACT byte length sent to AT+CCERTDOWN.
// ---------------------------------------------------------------------------

namespace tlsctx {

constexpr const char kIsrgRootX2Pem[] =
    "-----BEGIN CERTIFICATE-----\n"
    "MIICGzCCAaGgAwIBAgIQQdKd0XLq7qeAwSxs6S+HUjAKBggqhkjOPQQDAzBPMQsw\n"
    "CQYDVQQGEwJVUzEpMCcGA1UEChMgSW50ZXJuZXQgU2VjdXJpdHkgUmVzZWFyY2gg\n"
    "R3JvdXAxFTATBgNVBAMTDElTUkcgUm9vdCBYMjAeFw0yMDA5MDQwMDAwMDBaFw00\n"
    "MDA5MTcxNjAwMDBaME8xCzAJBgNVBAYTAlVTMSkwJwYDVQQKEyBJbnRlcm5ldCBT\n"
    "ZWN1cml0eSBSZXNlYXJjaCBHcm91cDEVMBMGA1UEAxMMSVNSRyBSb290IFgyMHYw\n"
    "EAYHKoZIzj0CAQYFK4EEACIDYgAEzZvVn4CDCuwJSvMWSj5cz3es3mcFDR0HttwW\n"
    "+1qLFNvicWDEukWVEYmO6gbf9yoWHKS5xcUy4APgHoIYOIvXRdgKam7mAHf7AlF9\n"
    "ItgKbppbd9/w+kHsOdx1ymgHDB/qo0IwQDAOBgNVHQ8BAf8EBAMCAQYwDwYDVR0T\n"
    "AQH/BAUwAwEB/zAdBgNVHQ4EFgQUfEKWrt5LSDv6kviejM9ti6lyN5UwCgYIKoZI\n"
    "zj0EAwMDaAAwZQIwe3lORlCEwkSHRhtFcP9Ymd70/aTSVaYgLXTWNLxBo1BfASdW\n"
    "tL4ndQavEi51mI38AjEAi/V3bNTIZargCyzuFJ0nN6T5U6VR5CmD1/iQMVtCnwr1\n"
    "/q4AaOeMSQ+2b1tbFfLn\n"
    "-----END CERTIFICATE-----\n"
    ;

constexpr size_t kIsrgRootX2PemLen = sizeof(kIsrgRootX2Pem) - 1;

}  // namespace tlsctx
