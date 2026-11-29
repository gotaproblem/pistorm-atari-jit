/*
 * astos_zip.h - unpacking a .zip for the file manager (see astos_zip.c).
 */
#ifndef ASTOS_ZIP_H
#define ASTOS_ZIP_H

/* 1 if the file starts like a zip ("PK\3\4") */
int zip_is(const char *path);
/* everything in it into dest (made); files written and entries left out
 * (encrypted, ZIP64, unknown method, unsafe name) counted. 0, or -1 + why */
int zip_extract(const char *zip, const char *dest, int *files, int *skipped,
                char *why, int why_len);

#endif
