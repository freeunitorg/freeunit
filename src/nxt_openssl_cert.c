
/*
 * Copyright (C) Valentin V. Bartenev
 * Copyright (C) NGINX, Inc.
 */

#include <nxt_main.h>
#include <nxt_conf.h>

#include <openssl/bio.h>
#include <openssl/pem.h>
#include <openssl/evp.h>
#include <openssl/x509.h>
#include <openssl/x509v3.h>
#include <openssl/rsa.h>
#include <openssl/err.h>


/* The buffer X509_NAME_get_text_by_NID() used to be given, less the NUL. */
#define NXT_CERT_NAME_TEXT_MAX  255

/*
 * The X509 name accessors were constified in stages, and not together:
 * X509_NAME_get_entry() and X509_NAME_ENTRY_get_data() took const arguments
 * from 1.1.0, but X509_NAME_get_index_by_NID() only from 3.0, and it is 4.0
 * that constified the values all three return.  Qualifying from 3.0 is what
 * satisfies every version at once -- an older header takes these pointers
 * non-const, and 4.0 hands them back const -- so the boundary is 3.0 rather
 * than the 1.1.0 the other guards in this file use.
 */

#if OPENSSL_VERSION_NUMBER >= 0x30000000L
#define NXT_X509_CONST  const
#else
#define NXT_X509_CONST
#endif


/*
 * OpenSSL 4.1 deprecates ASN1_STRING_length(), and the replacement does not
 * exist before 4.1.  The strings here come from a parsed certificate, so the
 * length fits in an int.
 */

#if OPENSSL_VERSION_NUMBER >= 0x40100000L
#define nxt_openssl_string_length(s)  ((int) ASN1_STRING_get_length(s))
#else
#define nxt_openssl_string_length(s)  ASN1_STRING_length(s)
#endif


struct nxt_cert_s {
    EVP_PKEY          *key;
    nxt_uint_t        count;
    X509              *chain[];
};


typedef struct {
    int        nid;
    nxt_str_t  name;
} nxt_cert_nid_t;


static nxt_cert_t *nxt_openssl_cert_bio(nxt_task_t *task, BIO *bio);
static int nxt_openssl_cert_pem_suffix(char *pem_str, const char *suffix);

static nxt_conf_value_t *nxt_openssl_cert_name_details(nxt_mp_t *mp,
    X509 *x509, nxt_bool_t issuer);
static nxt_int_t nxt_openssl_cert_name_text(NXT_X509_CONST X509_NAME *x509_name,
    int nid, nxt_str_t *str);
static nxt_conf_value_t *nxt_openssl_cert_alt_names_details(nxt_mp_t *mp,
    STACK_OF(GENERAL_NAME) *alt_names);


nxt_cert_t *
nxt_openssl_cert_mem(nxt_task_t *task, nxt_buf_mem_t *mbuf)
{
    BIO         *bio;
    nxt_cert_t  *cert;

    bio = BIO_new_mem_buf(mbuf->pos, nxt_buf_mem_used_size(mbuf));
    if (nxt_slow_path(bio == NULL)) {
        nxt_openssl_log_error(task, NXT_LOG_ALERT, "BIO_new_mem_buf() failed");
        return NULL;
    }

    cert = nxt_openssl_cert_bio(task, bio);

    BIO_free(bio);

    return cert;
}


nxt_cert_t *
nxt_openssl_cert_fd(nxt_task_t *task, nxt_fd_t fd)
{
    BIO         *bio;
    nxt_cert_t  *cert;

    bio = BIO_new_fd(fd, 0);
    if (nxt_slow_path(bio == NULL)) {
        nxt_openssl_log_error(task, NXT_LOG_ALERT, "BIO_new_fd() failed");
        return NULL;
    }

    cert = nxt_openssl_cert_bio(task, bio);

    BIO_free(bio);

    return cert;
}


static nxt_cert_t *
nxt_openssl_cert_bio(nxt_task_t *task, BIO *bio)
{
    int                  ret, suffix, key_id;
    long                 length, reason;
    char                 *type, *header;
    X509                 *x509;
    EVP_PKEY             *key;
    nxt_uint_t           nalloc;
    nxt_cert_t           *cert, *new_cert;
    u_char               *data;
    const u_char         *data_copy;
    PKCS8_PRIV_KEY_INFO  *p8inf;

    nalloc = 4;

    cert = nxt_zalloc(sizeof(nxt_cert_t) + nalloc * sizeof(X509 *));
    if (cert == NULL) {
        return NULL;
    }

    for ( ;; ) {
        ret = PEM_read_bio(bio, &type, &header, &data, &length);

        if (ret == 0) {
            reason = ERR_GET_REASON(ERR_peek_last_error());
            if (reason != PEM_R_NO_START_LINE) {
                nxt_openssl_log_error(task, NXT_LOG_ALERT,
                                      "PEM_read_bio() failed");
                goto fail;
            }

            ERR_clear_error();
            break;
        }

        nxt_debug(task, "PEM type: \"%s\"", type);

        key = NULL;
        x509 = NULL;
/*
        EVP_CIPHER_INFO  cipher;

        if (PEM_get_EVP_CIPHER_INFO(header, &cipher) != 0) {
            nxt_alert(task, "encrypted PEM isn't supported");
            goto done;
        }
*/
        if (nxt_strcmp(type, PEM_STRING_PKCS8) == 0) {
            nxt_alert(task, "PEM PKCS8 isn't supported");
            goto done;
        }

        if (nxt_strcmp(type, PEM_STRING_PKCS8INF) == 0) {
            data_copy = data;

            p8inf = d2i_PKCS8_PRIV_KEY_INFO(NULL, &data_copy, length);

            if (p8inf == NULL) {
                nxt_openssl_log_error(task, NXT_LOG_ALERT,
                                      "d2i_PKCS8_PRIV_KEY_INFO() failed");
                goto done;
            }

            key = EVP_PKCS82PKEY(p8inf);

            PKCS8_PRIV_KEY_INFO_free(p8inf);
            goto done;
        }

        suffix = nxt_openssl_cert_pem_suffix(type, PEM_STRING_PKCS8INF);

        if (suffix != 0) {

            /*
             * EVP_PKEY_asn1_find_str() and EVP_PKEY_asn1_get0_info() are
             * deprecated in OpenSSL 3.6.
             *
             * OBJ_sn2nid() cannot replace them: the pem_str stored in
             * EVP_PKEY_ASN1_METHOD ("EC", "RSA", "DSA") lives in a separate
             * namespace from the OBJ short-name database — e.g. OBJ_sn2nid
             * knows "id-ecPublicKey", not "EC".
             *
             * The only key types that ever appear in legacy "TYPE PRIVATE KEY"
             * PEM blocks are RSA, DSA, and EC, so an explicit table is both
             * complete and future-proof without touching the ASN1 method API.
             */
            {
                static const struct {
                    const char  *pem;
                    int          id;
                } pem_key_ids[] = {
                    { "RSA", EVP_PKEY_RSA },
                    { "DSA", EVP_PKEY_DSA },
                    { "EC",  EVP_PKEY_EC  },
                    { NULL, 0 }
                };

                char        key_type[64];
                nxt_uint_t  i;

                if ((size_t) suffix >= sizeof(key_type)) {
                    goto done;
                }

                nxt_memcpy(key_type, type, suffix);
                key_type[suffix] = '\0';

                key_id = 0;

                for (i = 0; pem_key_ids[i].pem != NULL; i++) {
                    if (nxt_strcmp(key_type, pem_key_ids[i].pem) == 0) {
                        key_id = pem_key_ids[i].id;
                        break;
                    }
                }

                if (key_id == 0) {
                    nxt_openssl_log_error(task, NXT_LOG_ALERT,
                                          "unknown PEM key type: \"%s\"",
                                          key_type);
                    goto done;
                }
            }

            data_copy = data;

            key = d2i_PrivateKey(key_id, NULL, &data_copy, length);
            goto done;
        }

        if (nxt_strcmp(type, PEM_STRING_X509) == 0
            || nxt_strcmp(type, PEM_STRING_X509_OLD) == 0)
        {
            data_copy = data;

            x509 = d2i_X509(NULL, &data_copy, length);
            if (x509 == NULL) {
                nxt_openssl_log_error(task, NXT_LOG_ALERT,
                                      "d2i_X509() failed");
            }

            goto done;
        }

        if (nxt_strcmp(type, PEM_STRING_X509_TRUSTED) == 0) {
            data_copy = data;

            x509 = d2i_X509_AUX(NULL, &data_copy, length);
            if (x509 == NULL) {
                nxt_openssl_log_error(task, NXT_LOG_ALERT,
                                      "d2i_X509_AUX() failed");
            }

            goto done;
        }

        if (nxt_strcmp(type, PEM_STRING_ECPARAMETERS) == 0) {
            /*
             * "openssl ecparam -genkey" writes the curve before the key.
             * The key names its curve itself, so the block is not needed.
             */
            OPENSSL_free(data);
            OPENSSL_free(header);
            OPENSSL_free(type);

            continue;
        }

        nxt_alert(task, "unsupported PEM type: \"%s\"", type);

    done:

        OPENSSL_free(data);
        OPENSSL_free(header);
        OPENSSL_free(type);

        if (key != NULL) {
            if (cert->key != NULL) {
                EVP_PKEY_free(key);
                nxt_alert(task, "multiple private keys in PEM");
                goto fail;
            }

            cert->key = key;
            continue;
        }

        if (x509 != NULL) {

            if (cert->count == nalloc) {
                nalloc += 4;

                new_cert = nxt_realloc(cert, sizeof(nxt_cert_t)
                                             + nalloc * sizeof(X509 *));
                if (new_cert == NULL) {
                    X509_free(x509);
                    goto fail;
                }

                cert = new_cert;
            }

            cert->chain[cert->count++] = x509;
            continue;
        }

        goto fail;
    }

    if (cert->key == NULL) {
        nxt_alert(task, "no key found");
        goto fail;
    }

    if (cert->count == 0) {
        nxt_alert(task, "no certificates found");
        goto fail;
    }

    /*
     * The leaf comes first in the bundle.  A key that belongs to another
     * certificate is refused here, at upload, instead of at the next
     * reconfiguration of every listener that names the bundle.
     */
    if (X509_check_private_key(cert->chain[0], cert->key) != 1) {
        nxt_openssl_log_error(task, NXT_LOG_ALERT,
                              "certificate and private key do not match");
        goto fail;
    }

    return cert;

fail:

    nxt_openssl_cert_destroy(cert);

    return NULL;
}


static int
nxt_openssl_cert_pem_suffix(char *pem_str, const char *suffix)
{
    char        *p;
    nxt_uint_t  pem_len, suffix_len;

    pem_len = strlen(pem_str);
    suffix_len = strlen(suffix);

    if (suffix_len + 1 >= pem_len) {
        return 0;
    }

    p = pem_str + pem_len - suffix_len;

    if (nxt_strcmp(p, suffix) != 0) {
        return 0;
    }

    p--;

    if (*p != ' ') {
        return 0;
    }

    return p - pem_str;
}


void
nxt_openssl_cert_destroy(nxt_cert_t *cert)
{
    nxt_uint_t  i;

    EVP_PKEY_free(cert->key);

    for (i = 0; i != cert->count; i++) {
        X509_free(cert->chain[i]);
    }

    nxt_free(cert);
}


/*
 * "digest" gets the SHA-256 digest of the SHA-256 digests of the
 * certificates, in bundle order.  Two bundles with the same digest hold the
 * same certificates.  They also hold the same key: nxt_openssl_cert_bio() has
 * checked the key against the first certificate, and one public key has
 * one private key.  The PEM text may still differ, in line breaks or in
 * the key format.  The router loads the same contexts from either.
 */
nxt_int_t
nxt_openssl_cert_digest(nxt_cert_t *cert, u_char *digest)
{
    u_char        *p, *buf;
    nxt_int_t     ret;
    nxt_uint_t    i;
    unsigned int  len;

    buf = nxt_malloc(cert->count * EVP_MAX_MD_SIZE);
    if (nxt_slow_path(buf == NULL)) {
        return NXT_ERROR;
    }

    ret = NXT_ERROR;
    p = buf;

    for (i = 0; i < cert->count; i++) {
        if (nxt_slow_path(X509_digest(cert->chain[i], EVP_sha256(), p, &len)
                          != 1))
        {
            nxt_thread_log_alert("X509_digest() failed");
            goto done;
        }

        p += len;
    }

    if (nxt_fast_path(EVP_Digest(buf, p - buf, digest, &len, EVP_sha256(),
                                 NULL) == 1
                      && len == NXT_CERT_DIGEST_LENGTH))
    {
        ret = NXT_OK;

    } else {
        nxt_thread_log_alert("EVP_Digest() failed");
    }

done:

    nxt_free(buf);

    return ret;
}


nxt_conf_value_t *
nxt_openssl_cert_details(nxt_mp_t *mp, nxt_cert_t *cert)
{
    BIO               *bio;
    X509              *x509;
    u_char            *end;
    EVP_PKEY          *key;
    const ASN1_TIME   *asn1_time;
    nxt_str_t         str;
    nxt_int_t         ret;
    nxt_uint_t        i;
    unsigned int      md_len;
    nxt_conf_value_t  *object, *chain, *element, *value;
    u_char            buf[256], md[EVP_MAX_MD_SIZE];

    static const u_char  hex[] = "0123456789ABCDEF";

    static const nxt_str_t key_str = nxt_string("key");
    static const nxt_str_t chain_str = nxt_string("chain");
    static const nxt_str_t fingerprint_str = nxt_string("fingerprint");
    static const nxt_str_t since_str = nxt_string("since");
    static const nxt_str_t until_str = nxt_string("until");
    static const nxt_str_t issuer_str = nxt_string("issuer");
    static const nxt_str_t subject_str = nxt_string("subject");
    static const nxt_str_t validity_str = nxt_string("validity");

    object = nxt_conf_create_object(mp, 3);
    if (nxt_slow_path(object == NULL)) {
        return NULL;
    }

    if (cert->key != NULL) {
        key = cert->key;

        switch (EVP_PKEY_base_id(key)) {
        case EVP_PKEY_RSA:
            end = nxt_sprintf(buf, buf + sizeof(buf), "RSA (%d bits)",
                              EVP_PKEY_bits(key));

            str.length = end - buf;
            str.start = buf;
            break;

        case EVP_PKEY_DH:
            end = nxt_sprintf(buf, buf + sizeof(buf), "DH (%d bits)",
                              EVP_PKEY_bits(key));

            str.length = end - buf;
            str.start = buf;
            break;

        case EVP_PKEY_EC:
            nxt_str_set(&str, "ECDH");
            break;

        default:
            nxt_str_set(&str, "unknown");
        }

        ret = nxt_conf_set_member_string_dup(object, mp, &key_str, &str, 0);

        if (nxt_slow_path(ret != NXT_OK)) {
            return NULL;
        }

    } else {
        nxt_conf_set_member_null(object, &key_str, 0);
    }

    /*
     * The SHA-256 fingerprint of the server certificate, in the form
     * "openssl x509 -fingerprint -sha256" prints: uppercase hex, a colon
     * between the bytes.  A renewal script compares it with the
     * fingerprint of the file it has, and uploads only a new one.
     */

    if (nxt_slow_path(X509_digest(cert->chain[0], EVP_sha256(), md, &md_len)
                      != 1))
    {
        nxt_thread_log_alert("X509_digest() failed");
        return NULL;
    }

    end = buf;

    for (i = 0; i < md_len; i++) {
        if (i != 0) {
            *end++ = ':';
        }

        *end++ = hex[md[i] >> 4];
        *end++ = hex[md[i] & 0x0f];
    }

    str.length = end - buf;
    str.start = buf;

    ret = nxt_conf_set_member_string_dup(object, mp, &fingerprint_str, &str,
                                         1);
    if (nxt_slow_path(ret != NXT_OK)) {
        return NULL;
    }

    chain = nxt_conf_create_array(mp, cert->count);
    if (nxt_slow_path(chain == NULL)) {
        return NULL;
    }

    for (i = 0; i < cert->count; i++) {
        element = nxt_conf_create_object(mp, 3);
        if (nxt_slow_path(element == NULL)) {
            return NULL;
        }

        x509 = cert->chain[i];

        value = nxt_openssl_cert_name_details(mp, x509, 0);
        if (value == NULL) {
            return NULL;
        }

        nxt_conf_set_member(element, &subject_str, value, 0);

        value = nxt_openssl_cert_name_details(mp, x509, 1);
        if (value == NULL) {
            return NULL;
        }

        nxt_conf_set_member(element, &issuer_str, value, 1);

        value = nxt_conf_create_object(mp, 2);
        if (nxt_slow_path(value == NULL)) {
            return NULL;
        }

        bio = BIO_new(BIO_s_mem());
        if (nxt_slow_path(bio == NULL)) {
            return NULL;
        }

        asn1_time = X509_get0_notBefore(x509);

        ret = ASN1_TIME_print(bio, asn1_time);

        if (nxt_fast_path(ret == 1)) {
            str.length = BIO_get_mem_data(bio, &str.start);
            ret = nxt_conf_set_member_string_dup(value, mp, &since_str, &str,
                                                 0);
        } else {
            ret = NXT_ERROR;
        }

        BIO_free(bio);

        if (nxt_slow_path(ret != NXT_OK)) {
            return NULL;
        }

        bio = BIO_new(BIO_s_mem());
        if (nxt_slow_path(bio == NULL)) {
            return NULL;
        }

        asn1_time = X509_get0_notAfter(x509);

        ret = ASN1_TIME_print(bio, asn1_time);

        if (nxt_fast_path(ret == 1)) {
            str.length = BIO_get_mem_data(bio, &str.start);
            ret = nxt_conf_set_member_string_dup(value, mp, &until_str, &str,
                                                 1);
        } else {
            ret = NXT_ERROR;
        }

        BIO_free(bio);

        if (nxt_slow_path(ret != NXT_OK)) {
            return NULL;
        }

        nxt_conf_set_member(element, &validity_str, value, 2);

        nxt_conf_set_element(chain, i, element);
    }

    nxt_conf_set_member(object, &chain_str, chain, 2);

    return object;
}


static nxt_conf_value_t *
nxt_openssl_cert_name_details(nxt_mp_t *mp, X509 *x509, nxt_bool_t issuer)
{
    NXT_X509_CONST          X509_NAME  *x509_name;
    nxt_str_t               str;
    nxt_int_t               ret, found;
    nxt_uint_t              i, n, count;
    nxt_conf_value_t        *object, *names;
    STACK_OF(GENERAL_NAME)  *alt_names;

    static const nxt_cert_nid_t  nids[] = {
        { NID_commonName, nxt_string("common_name") },
        { NID_countryName, nxt_string("country") },
        { NID_stateOrProvinceName, nxt_string("state_or_province") },
        { NID_localityName, nxt_string("locality") },
        { NID_organizationName, nxt_string("organization") },
        { NID_organizationalUnitName, nxt_string("department") },
    };

    static const nxt_str_t alt_names_str = nxt_string("alt_names");

    count = 0;

    x509_name = issuer ? X509_get_issuer_name(x509)
                       : X509_get_subject_name(x509);

    for (n = 0; n != nxt_nitems(nids); n++) {

        if (X509_NAME_get_index_by_NID(x509_name, nids[n].nid, -1) < 0) {
            continue;
        }

        count++;
    }

    alt_names = X509_get_ext_d2i(x509, issuer ? NID_issuer_alt_name
                                              : NID_subject_alt_name,
                                 NULL, NULL);

    if (alt_names != NULL) {
        names = nxt_openssl_cert_alt_names_details(mp, alt_names);

        sk_GENERAL_NAME_pop_free(alt_names, GENERAL_NAME_free);

        if (nxt_slow_path(names == NULL)) {
            return NULL;
        }

        count++;

    } else {
        names = NULL;
    }

    object = nxt_conf_create_object(mp, count);
    if (nxt_slow_path(object == NULL)) {
        return NULL;
    }

    for (n = 0, i = 0; n != nxt_nitems(nids) && i != count; n++) {

        found = nxt_openssl_cert_name_text(x509_name, nids[n].nid, &str);

        if (n == 1 && names != NULL) {
            nxt_conf_set_member(object, &alt_names_str, names, i++);
        }

        if (found != NXT_OK) {
            continue;
        }

        /*
         * X509_NAME_get_text_by_NID() used to copy into a 256 byte buffer and
         * report the truncated length.  Keep that cap: it is what the control
         * API has always reported for pathologically long names.
         */

        if (str.length > NXT_CERT_NAME_TEXT_MAX) {
            str.length = NXT_CERT_NAME_TEXT_MAX;
        }

        ret = nxt_conf_set_member_string_dup(object, mp, &nids[n].name,
                                             &str, i++);
        if (nxt_slow_path(ret != NXT_OK)) {
            return NULL;
        }
    }

    return object;
}


/*
 * Return the raw contents of the first entry of x509_name that carries nid,
 * or NXT_DECLINED if there is none.
 *
 * This replaces X509_NAME_get_text_by_NID(), deprecated in OpenSSL 4.0.  The
 * old function copied the entry verbatim into the caller's buffer; the entry
 * accessors hand out the same bytes without the copy, pointing into the
 * certificate, which outlives the returned string here.
 *
 * As before the bytes are neither NUL terminated nor guaranteed free of
 * embedded NULs, so the caller must keep treating them as a counted string.
 */

static nxt_int_t
nxt_openssl_cert_name_text(NXT_X509_CONST X509_NAME *x509_name, int nid,
    nxt_str_t *str)
{
    int             i, len;
    NXT_X509_CONST  ASN1_STRING      *data;
    NXT_X509_CONST  X509_NAME_ENTRY  *entry;

    i = X509_NAME_get_index_by_NID(x509_name, nid, -1);
    if (i < 0) {
        return NXT_DECLINED;
    }

    entry = X509_NAME_get_entry(x509_name, i);
    if (nxt_slow_path(entry == NULL)) {
        return NXT_DECLINED;
    }

    data = X509_NAME_ENTRY_get_data(entry);

    len = nxt_openssl_string_length(data);
    if (nxt_slow_path(len < 0)) {
        return NXT_DECLINED;
    }

    str->length = len;
    str->start = (u_char *) ASN1_STRING_get0_data(data);

    return NXT_OK;
}


static nxt_conf_value_t *
nxt_openssl_cert_alt_names_details(nxt_mp_t *mp,
    STACK_OF(GENERAL_NAME) *alt_names)
{
    nxt_str_t         str;
    nxt_int_t         ret;
    nxt_uint_t        i, n, count;
    GENERAL_NAME      *name;
    nxt_conf_value_t  *array;

    count = sk_GENERAL_NAME_num(alt_names);
    n = 0;

    for (i = 0; i != count; i++) {
        name = sk_GENERAL_NAME_value(alt_names, i);

        if (name->type != GEN_DNS) {
            continue;
        }

        n++;
    }

    array = nxt_conf_create_array(mp, n);
    if (nxt_slow_path(array == NULL)) {
        return NULL;
    }

    for (n = 0, i = 0; n != count; n++) {
        name = sk_GENERAL_NAME_value(alt_names, n);

        if (name->type != GEN_DNS) {
            continue;
        }

        str.length = nxt_openssl_string_length(name->d.dNSName);
        str.start = (u_char *) ASN1_STRING_get0_data(name->d.dNSName);

        ret = nxt_conf_set_element_string_dup(array, mp, i++, &str);
        if (nxt_slow_path(ret != NXT_OK)) {
            return NULL;
        }
    }

    return array;
}
