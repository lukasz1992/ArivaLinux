/* tlshw: the AES parts of BearSSL done by the DSC engine */
#ifndef TLSHW_H
#define TLSHW_H

#include <bearssl.h>

extern const br_sslrec_in_cbc_class tlshw_in_cbc;
extern const br_sslrec_out_cbc_class tlshw_out_cbc;
extern const br_block_ctr_class tlshw_ctr;		/* for GCM: the GHASH stays with BearSSL */

#endif
