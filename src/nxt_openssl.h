/*
 * Copyright (C) FreeUnit contributors.
 */

#ifndef _NXT_OPENSSL_H_INCLUDED_
#define _NXT_OPENSSL_H_INCLUDED_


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

nxt_inline nxt_int_t
nxt_openssl_name_text(NXT_X509_CONST X509_NAME *x509_name, int nid,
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

    len = ASN1_STRING_length(data);
    if (nxt_slow_path(len < 0)) {
        return NXT_DECLINED;
    }

    str->length = len;
    str->start = (u_char *) ASN1_STRING_get0_data(data);

    return NXT_OK;
}


#endif /* _NXT_OPENSSL_H_INCLUDED_ */
