/**
 * AnimeS5 - PS5 native title name resolution.
 *
 * The payload SDK's libc netdb.o calls sceNetResolverStartNtoa with a zero
 * timeout and zero retries. Inside a title sandbox that call can wait for
 * ever when the console's DNS forwarder does not answer, which is exactly
 * what happens when nanoDNS is slow or a name is black-holed: libcurl's
 * resolver thread never returns, the request never reaches a connect() and
 * the proxy sees no traffic at all.
 *
 * This replaces netdb.o (deleted from the bundled libc in build_title.sh)
 * with a bounded resolver built on the console's own sceNetResolver, the
 * same approach that was verified on hardware in ps5-native-app-boilerplate
 * (GPL-3.0-or-later, examples/update-check/console_curl.c):
 *   - IPv4, one address per name, 4 s per try with 1 retry (max ~8 s);
 *   - a small net pool and resolver per lookup, so any thread may call it;
 *   - getaddrinfo honours AF_UNSPEC/AF_INET, AI_NUMERICHOST and AI_PASSIVE;
 *   - getnameinfo is numeric only; gethostbyname returns NULL (curl uses
 *     getaddrinfo); fnmatch supports '*' and '?'.
 *
 * The app's HTTP client also calls animes5_resolve_host() directly before a
 * request, so a name lookup is timed and logged explicitly and curl never has
 * to spawn a resolver thread at all on the console.
 */

#include <arpa/inet.h>
#include <errno.h>
#include <fnmatch.h>
#include <netdb.h>
#include <netinet/in.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>

/* libSceNet (linked through the SDK's import stubs). */
extern int sceNetPoolCreate(const char *name, int size, int flags);
extern int sceNetPoolDestroy(int pool);
extern int sceNetResolverCreate(const char *name, int pool, int flags);
extern int sceNetResolverDestroy(int resolver);
extern int sceNetResolverStartNtoa(int resolver, const char *hostname, struct in_addr *address,
                                   int timeout_us, int retries, int flags);

#define ANIMES5_DNS_TIMEOUT_US 3000000 /* per try */
#define ANIMES5_DNS_RETRIES 1          /* one retry after the first try */

/* Resolves `name` to an IPv4 address with a hard deadline. `sce_code` receives
 * the console's return code (0 on success, negative otherwise). Returns 0 on
 * success or an EAI_* code. Safe from any thread. */
static int lookup_ipv4(const char *name, struct in_addr *out, int *sce_code)
{
    if (sce_code != NULL)
        *sce_code = 0;
    if (name == NULL || name[0] == '\0')
        return EAI_NONAME;
    if (inet_pton(AF_INET, name, out) == 1)
        return 0;

    const int pool = sceNetPoolCreate("animes5_dns", 16 * 1024, 0);
    if (pool < 0)
    {
        if (sce_code != NULL)
            *sce_code = pool;
        return EAI_MEMORY;
    }
    int result = EAI_FAIL;
    int code = 0;
    const int resolver = sceNetResolverCreate("animes5_dns", pool, 0);
    if (resolver >= 0)
    {
        code = sceNetResolverStartNtoa(resolver, name, out, ANIMES5_DNS_TIMEOUT_US,
                                       ANIMES5_DNS_RETRIES, 0);
        /* Positive values are resolver errors as well; only 0 is success. */
        result = code == 0 ? 0 : EAI_NONAME;
        (void)sceNetResolverDestroy(resolver);
    }
    else
    {
        code = resolver;
    }
    (void)sceNetPoolDestroy(pool);
    if (sce_code != NULL)
        *sce_code = code;
    return result;
}

/* Exported to the C++ HTTP client: resolves a hostname to a dotted IPv4
 * string. Returns 0 on success, EAI_* on failure, the console code in
 * `sce_code`. */
int animes5_resolve_host(const char *host, char *ip_out, int ip_out_size, int *sce_code)
{
    struct in_addr address;
    memset(&address, 0, sizeof(address));
    const int failed = lookup_ipv4(host, &address, sce_code);
    if (failed != 0)
        return failed;
    if (ip_out == NULL || ip_out_size <= 0)
        return 0;
    if (inet_ntop(AF_INET, &address, ip_out, (socklen_t)ip_out_size) == NULL)
        return EAI_FAIL;
    return 0;
}

int getaddrinfo(const char *node, const char *service, const struct addrinfo *hints,
                struct addrinfo **result)
{
    if (result == NULL)
        return EAI_FAIL;
    *result = NULL;
    const int family = hints != NULL ? hints->ai_family : AF_UNSPEC;
    if (family != AF_UNSPEC && family != AF_INET)
        return EAI_FAMILY;

    struct in_addr address;
    address.s_addr = htonl(INADDR_LOOPBACK);
    if (node != NULL)
    {
        if (hints != NULL && (hints->ai_flags & AI_NUMERICHOST) != 0)
        {
            if (inet_pton(AF_INET, node, &address) != 1)
                return EAI_NONAME;
        }
        else
        {
            const int failed = lookup_ipv4(node, &address, NULL);
            if (failed != 0)
                return failed;
        }
    }
    else if (hints != NULL && (hints->ai_flags & AI_PASSIVE) != 0)
    {
        address.s_addr = htonl(INADDR_ANY);
    }

    struct addrinfo *entry = calloc(1, sizeof(struct addrinfo) + sizeof(struct sockaddr_in));
    if (entry == NULL)
        return EAI_MEMORY;
    struct sockaddr_in *in = (struct sockaddr_in *)(entry + 1);
    in->sin_len = sizeof(*in);
    in->sin_family = AF_INET;
    in->sin_port = htons((uint16_t)(service != NULL ? atoi(service) : 0));
    in->sin_addr = address;
    entry->ai_family = AF_INET;
    entry->ai_socktype = hints != NULL && hints->ai_socktype != 0 ? hints->ai_socktype : SOCK_STREAM;
    entry->ai_protocol = hints != NULL ? hints->ai_protocol : 0;
    entry->ai_addrlen = sizeof(*in);
    entry->ai_addr = (struct sockaddr *)in;
    *result = entry;
    return 0;
}

void freeaddrinfo(struct addrinfo *entry)
{
    free(entry);
}

const char *gai_strerror(int code)
{
    switch (code)
    {
    case 0:
        return "no error";
    case EAI_NONAME:
        return "the name was not found or the lookup timed out";
    case EAI_FAMILY:
        return "address family not supported";
    case EAI_MEMORY:
        return "out of memory";
    case EAI_FAIL:
        return "the name lookup failed";
    case EAI_SERVICE:
        return "service not supported";
    default:
        return "name lookup error";
    }
}

struct hostent *gethostbyname(const char *name)
{
    (void)name;
    return NULL; /* libcurl uses getaddrinfo */
}

int gethostbyname_r(const char *name, struct hostent *ret, char *buf, size_t buflen,
                    struct hostent **result, int *h_errnop)
{
    (void)name;
    (void)ret;
    (void)buf;
    (void)buflen;
    if (result != NULL)
        *result = NULL;
    if (h_errnop != NULL)
        *h_errnop = HOST_NOT_FOUND;
    return EIO;
}

struct hostent *gethostbyaddr(const void *addr, socklen_t len, int type)
{
    (void)addr;
    (void)len;
    (void)type;
    return NULL;
}

int getnameinfo(const struct sockaddr *address, socklen_t length, char *host, size_t host_size,
                char *service, size_t service_size, int flags)
{
    (void)flags;
    if (address == NULL || address->sa_family != AF_INET || length < sizeof(struct sockaddr_in))
        return EAI_FAMILY;
    const struct sockaddr_in *in = (const struct sockaddr_in *)address;
    if (host != NULL && host_size != 0 &&
        inet_ntop(AF_INET, &in->sin_addr, host, (socklen_t)host_size) == NULL)
        return EAI_FAIL;
    if (service != NULL && service_size != 0)
        snprintf(service, service_size, "%u", (unsigned)ntohs(in->sin_port));
    return 0;
}

/* '*' and '?' only: what libcurl's wildcard matching asks for. */
int fnmatch(const char *pattern, const char *text, int flags)
{
    (void)flags;
    for (; *pattern != '\0'; ++pattern, ++text)
    {
        if (*pattern == '*')
        {
            while (*pattern == '*')
                ++pattern;
            if (*pattern == '\0')
                return 0;
            for (; *text != '\0'; ++text)
            {
                if (fnmatch(pattern, text, flags) == 0)
                    return 0;
            }
            return FNM_NOMATCH;
        }
        if (*text == '\0' || (*pattern != '?' && *pattern != *text))
            return FNM_NOMATCH;
    }
    return *text == '\0' ? 0 : FNM_NOMATCH;
}

int *__h_errno(void)
{
    static _Thread_local int value = HOST_NOT_FOUND;
    return &value;
}

const char *hstrerror(int err)
{
    (void)err;
    return "Host not found";
}

struct servent *getservbyname(const char *name, const char *proto)
{
    (void)name;
    (void)proto;
    return NULL;
}

int getservbyname_r(const char *name, const char *proto, struct servent *ret, char *buf,
                    size_t buflen, struct servent **result)
{
    (void)name;
    (void)proto;
    (void)ret;
    (void)buf;
    (void)buflen;
    if (result != NULL)
        *result = NULL;
    return -1;
}

struct servent *getservbyport(int port, const char *proto)
{
    (void)port;
    (void)proto;
    return NULL;
}

int getservbyport_r(int port, const char *proto, struct servent *ret, char *buf, size_t buflen,
                    struct servent **result)
{
    (void)port;
    (void)proto;
    (void)ret;
    (void)buf;
    (void)buflen;
    if (result != NULL)
        *result = NULL;
    return -1;
}

struct protoent *getprotobyname(const char *name)
{
    (void)name;
    return NULL;
}
