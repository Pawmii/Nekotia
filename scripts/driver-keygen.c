// First build only. Never open an existing key or print private material.
#include <openssl/pem.h>
#include <stdio.h>
#include <sys/stat.h>

int main(int argc, char **argv) {
    if (argc != 3) return 1;
    umask(0077);
    EVP_PKEY *key = EVP_PKEY_Q_keygen(NULL, NULL, "ED25519");
    if (!key) return 1;
    FILE *priv = fopen(argv[1], "wx");
    if (!priv) return 1;
    FILE *pub = fopen(argv[2], "wx");
    if (!pub || !PEM_write_PrivateKey(priv, key, NULL, NULL, 0, NULL, NULL) ||
        !PEM_write_PUBKEY(pub, key) || fclose(priv) || fclose(pub)) return 1;
    EVP_PKEY_free(key);
    return 0;
}
