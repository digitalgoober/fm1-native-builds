/* Included first in every firmware source when porting for macOS: ELF section names, which firmwares
 * use to place code and tables on the FM-1's chip, are not valid Mach-O sections; on a computer the
 * placement means nothing, so the attribute becomes "used". */
#define section(x) __used__
#define __section__(x) __used__
