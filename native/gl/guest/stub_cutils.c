/* 只在連結時使用：真正的 libcutils.so 由客體韌體提供。 */
int ashmem_create_region(const char* name, unsigned long size) { return -1; }
int property_get(const char* key, char* value, const char* def) { return 0; }
