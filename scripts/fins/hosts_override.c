/*
 * TEST ONLY: an LD_PRELOAD library for scripts/fins/process-integration-test.sh.
 *
 * getaddrinfo() answers the host names listed in the file named by IEG_TEST_HOSTS (lines
 * "<IPv4 address> <name>", '#' starts a comment) with that address, and passes every other
 * lookup to the real getaddrinfo(). The file is read again on every call, so a test can move a
 * host name to another address while the process runs: the way a replaced PLC or a recreated
 * container behaves behind DNS, without root, network namespaces or a DNS server. The listed
 * address itself goes through the real getaddrinfo(), so callers get an ordinary result (and
 * free it with the ordinary freeaddrinfo()).
 *
 * Built by the test with: cc -shared -fPIC -o hosts_override.so hosts_override.c -ldl
 */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <netdb.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef int (*getaddrinfo_function)(const char*, const char*, const struct addrinfo*,
                                    struct addrinfo**);

static getaddrinfo_function real_getaddrinfo;

/* Runs when the library is loaded, before the program starts any thread. */
__attribute__((constructor)) static void find_real_getaddrinfo(void)
{
    /* POSIX-sanctioned conversion of dlsym()'s object pointer to a function pointer. */
    *(void**)(&real_getaddrinfo) = dlsym(RTLD_NEXT, "getaddrinfo");
}

/* Copies the address listed for `name` in `path` into `address`; 0 if none is listed. */
static int listed_address(const char* path, const char* name, char* address, size_t size)
{
    FILE* file = fopen(path, "re");
    if (file == NULL) {
        return 0;
    }
    char line[512];
    int found = 0;
    while (!found && fgets(line, sizeof line, file) != NULL) {
        char listed[64];
        char host[256];
        if (line[0] != '#' && sscanf(line, "%63s %255s", listed, host) == 2 &&
            strcmp(host, name) == 0) {
            snprintf(address, size, "%s", listed);
            found = 1;
        }
    }
    fclose(file);
    return found;
}

int getaddrinfo(const char* node, const char* service, const struct addrinfo* hints,
                struct addrinfo** result)
{
    if (real_getaddrinfo == NULL) {
        return EAI_SYSTEM;
    }
    const char* path = getenv("IEG_TEST_HOSTS");
    char address[64];
    if (node != NULL && path != NULL && listed_address(path, node, address, sizeof address)) {
        return real_getaddrinfo(address, service, hints, result);
    }
    return real_getaddrinfo(node, service, hints, result);
}
