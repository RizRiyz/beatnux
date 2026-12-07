/* A pass-through iconv for the SFTP server.  It converts file names between
 * the wire's UTF-8 and the local encoding (nl_langinfo(CODESET): "UTF-8", or
 * "ASCII" in musl's C locale).  On Linux names are bytes, so both directions
 * copy them as they are.  Linked before libc, it keeps musl's iconv and its
 * charset tables (~150 KB of Chinese, Japanese and Korean maps) out of the
 * binary.  Any other encoding is refused (EINVAL), as iconv_open documents. */
#include <errno.h>
#include <iconv.h>
#include <string.h>
#include <strings.h>

static int known(const char *e)
{
	return !strcasecmp(e, "UTF-8") || !strcasecmp(e, "UTF8") || !strcasecmp(e, "ASCII") ||
	       !strcasecmp(e, "US-ASCII") || !strcasecmp(e, "ANSI_X3.4-1968");
}

iconv_t iconv_open(const char *to, const char *from)
{
	if (!known(to) || !known(from)) {
		errno = EINVAL;
		return (iconv_t)-1;
	}
	return (iconv_t)1;
}

size_t iconv(iconv_t cd, char **restrict in, size_t *restrict inleft, char **restrict out,
	     size_t *restrict outleft)
{
	(void)cd;
	if (!in || !*in)	/* reset: no state */
		return 0;
	size_t n = *inleft < *outleft ? *inleft : *outleft;
	memcpy(*out, *in, n);
	*in += n, *inleft -= n;
	*out += n, *outleft -= n;
	if (*inleft) {
		errno = E2BIG;
		return (size_t)-1;
	}
	return 0;
}

int iconv_close(iconv_t cd)
{
	(void)cd;
	return 0;
}
