## NGAP library

The AMF uses the NGAP library of oai-cn5g-common-src (submodule `src/common-src`). Its C code is generated with asn1c from
3GPP TS 38.413 v18.11.0 (Rel-18); nothing is generated in this repository.

The ASN.1 sources, the asn1c version and command, the post-processing steps and the receiver behaviour for not comprehended
procedures and IEs (TS 38.413 clause 10) are described in `src/common-src/ngap/README.md`.
