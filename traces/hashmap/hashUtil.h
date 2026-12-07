#ifndef _HASHUTIL_H
#define _HASHUTIL_H

unsigned int hashMysqlNR(const char *key, unsigned int len);
unsigned int hashMysqlNRCaseUp(const char *key, unsigned int len);
unsigned long hashPhp(char *arKey, unsigned int nKeyLength);
unsigned long hashOpenSSL(char *str, int capacity);
unsigned int hash(char *str);
void hashTest(void);

#endif