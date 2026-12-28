/*
 * Copyright 2026, Ian Dumych, idumych@gmail.com.
 * SPDX-License-Identifier: MIT
 */
#ifndef TEST_CERTIFICATE_H
#define TEST_CERTIFICATE_H


#include <stdio.h>
#include <stdlib.h>

#include <openssl/evp.h>
#include <openssl/pem.h>
#include <openssl/ssl.h>
#include <openssl/x509v3.h>


/*!	Creates the context of a TLS server with a new self-signed certificate for
	\a names (such as "IP:127.0.0.1"), and adds the certificate to the file
	at \a trustPath. Sockets trust the ones in there, if this is called
	before the first of them connects.
*/
static inline SSL_CTX*
create_test_server_context(const char* names, const char* trustPath)
{
	EVP_PKEY* key = EVP_EC_gen("P-256");
	X509* certificate = X509_new();
	X509_set_version(certificate, X509_VERSION_3);
	ASN1_INTEGER_set(X509_get_serialNumber(certificate), rand());
	X509_gmtime_adj(X509_getm_notBefore(certificate), -86400);
	X509_gmtime_adj(X509_getm_notAfter(certificate), 86400);
	X509_set_pubkey(certificate, key);

	// The subject differs, so that each certificate is found in the file
	X509_NAME* subject = X509_get_subject_name(certificate);
	X509_NAME_add_entry_by_txt(subject, "CN", MBSTRING_ASC,
		(const unsigned char*)names, -1, -1, 0);
	X509_set_issuer_name(certificate, subject);

	X509_EXTENSION* extension = X509V3_EXT_conf_nid(NULL, NULL,
		NID_subject_alt_name, names);
	SSL_CTX* context = SSL_CTX_new(TLS_server_method());
	FILE* file = fopen(trustPath, "a");
	if (extension == NULL || file == NULL
		|| X509_add_ext(certificate, extension, -1) != 1
		|| X509_sign(certificate, key, EVP_sha256()) == 0
		|| PEM_write_X509(file, certificate) != 1
		|| SSL_CTX_use_certificate(context, certificate) != 1
		|| SSL_CTX_use_PrivateKey(context, key) != 1) {
		fprintf(stderr, "cannot create a certificate for %s\n", names);
		exit(2);
	}
	fclose(file);
	setenv("SSL_CERT_FILE", trustPath, 1);
	return context;
}


#endif	// TEST_CERTIFICATE_H
