#!/bin/sh
# Build Beatnux M1 inside the toolchain container (run via tools/tc.sh):
#   tools/tc.sh 'sh tools/build-m1.sh [sbi] [busybox] [e2fsprogs] [dropbear] [tls] [bt] [net] [fastfetch] [iperf3] [openssl] [desk] [rootfs] [dtb] [kernel]'   (default: all)
# Outputs in build/: fw_jump.bin, beat.dtb, Image, rootfs.squashfs.
# The kernel tree lives in the Docker volume (/br/beat-linux/linux, case-sensitive)
# with scripts/patch-linux-m1.py applied.
set -e
W=/w
B=$W/build
K=/br/beat-linux/linux
KO=/br/beat-linux/kbuild
BB=/br/beat-linux/busybox
X=riscv32-buildroot-linux-musl-
J=$(nproc)
# small static binaries: -Os, link-time optimisation, unused sections dropped,
# no unwind tables (C programs here never unwind: -150 KB over the root).
# No strict aliasing: with LTO, GCC used a stale pointer in mdnsd's name
# compression (a char * written through an unsigned char **), and it crashed
SM="-Os -flto -fno-strict-aliasing -ffunction-sections -fdata-sections -fno-asynchronous-unwind-tables -fno-unwind-tables"
SMLD="-static -flto -Os -Wl,--gc-sections"
mkdir -p "$B" "$KO"
[ $# -eq 0 ] && set -- sbi busybox e2fsprogs dropbear tls bt net desk rootfs dtb kernel

for step in "$@"; do
case $step in
sbi)
	mkdir -p "$B/sbi"
	make -s -C $W/opensbi O="$B/sbi" PLATFORM_DIR=$W/sbi CROSS_COMPILE=$X \
		PLATFORM_RISCV_XLEN=32 -j"$J" > "$B/sbi.log" 2>&1 || { grep -v basename "$B/sbi.log"; exit 1; }
	grep -v basename "$B/sbi.log" | grep -i warning || true
	# OpenSBI's slot is 192 KiB (hart0/main/beat_layout.h, the dts): its image, then
	# its stack (8 KiB) and heap (36 KiB).  It protects its R/W part as one block,
	# a power of two: that block must be 0x50f20000-0x50f2ffff, inside the slot.
	e=$(${X}nm "$B/sbi/platform/sbi/firmware/fw_jump.elf" | sed -n 's/ B _fw_end$//p')
	r=$(${X}nm "$B/sbi/platform/sbi/firmware/fw_jump.elf" | sed -n 's/ D _fw_rw_start$//p')
	if [ "$r" != 50f20000 ] || [ $((0x$e + 0x2000 + 0x9000)) -gt $((0x50f30000)) ]; then
		echo "OpenSBI does not fit its 192 KiB slot (R/W at $r, image end $e)"; exit 1
	fi
	cp "$B/sbi/platform/sbi/firmware/fw_jump.bin" "$B/fw_jump.bin"
	ls -l "$B/fw_jump.bin"
	;;
busybox)
	if [ ! -d "$BB" ]; then
		mkdir -p "$BB"
		tar -xjf /br/dl/busybox/busybox-1.38.0.tar.bz2 -C "$BB" --strip-components=1
	fi
	cd "$BB"
	[ -f .config ] || {
		make -s defconfig
		sed -i -e 's/^# CONFIG_STATIC is not set/CONFIG_STATIC=y/' \
		    -e 's/^CONFIG_TC=y/# CONFIG_TC is not set/' \
		    -e 's/^CONFIG_FEATURE_TC_INGRESS=y/# CONFIG_FEATURE_TC_INGRESS is not set/' \
		    -e 's/^CONFIG_SHA1_HWACCEL=y/# CONFIG_SHA1_HWACCEL is not set/' \
		    -e 's/^CONFIG_SHA256_HWACCEL=y/# CONFIG_SHA256_HWACCEL is not set/' \
		    -e 's/^CONFIG_HWCLOCK=y/# CONFIG_HWCLOCK is not set/' .config
		yes "" | make -s oldconfig >/dev/null
	}
	# passwords hashed with SHA-512 (dropbear checks them with musl's crypt), not DES
	sed -i 's/^CONFIG_FEATURE_DEFAULT_PASSWD_ALGO=.*/CONFIG_FEATURE_DEFAULT_PASSWD_ALGO="sha512"/' .config
	# zram swap needs no UUID: mkswap's getrandom() then cannot wait on the random pool
	sed -i 's/^CONFIG_FEATURE_MKSWAP_UUID=y/# CONFIG_FEATURE_MKSWAP_UUID is not set/' .config
	# init erases a flash that holds something other than UBI
	sed -i 's/^# CONFIG_FLASH_ERASEALL is not set/CONFIG_FLASH_ERASEALL=y/' .config
	# left out (the root's space): BusyBox's TLS (it does not check certificates;
	# curl does HTTPS), its ext2-only mke2fs (e2fsprogs'), telnet (SSH), FTP, mail,
	# printing, inetd and the runit service tools
	for o in TLS SSL_CLIENT FEATURE_WGET_HTTPS MKE2FS MKFS_EXT2 TELNET TELNETD FTPD FTPGET \
		FTPPUT SENDMAIL POPMAILDIR REFORMIME MAKEMIME LPD LPR LPQ INETD CHPST SETUIDGID \
		ENVUIDGID ENVDIR SOFTLIMIT RUNSV RUNSVDIR SV SVLOGD LINUXRC MAN; do
		sed -i "s/^CONFIG_$o=y/# CONFIG_$o is not set/" .config
	done
	yes "" | make -s oldconfig >/dev/null
	rm -f busybox.links	# make does not remake it when the applets change
	make -s CROSS_COMPILE=$X -j"$J" busybox busybox.links
	${X}strip -o "$B/busybox" busybox
	cp busybox.links "$B/busybox.links"
	ls -l "$B/busybox"
	cd $W
	;;
dtb)
	dtc -I dts -O dtb -o "$B/beat.dtb" $W/dts/beat-esp32s31.dts
	ls -l "$B/beat.dtb"
	;;
e2fsprogs)
	# mke2fs + e2fsck (static): a journaled ext4 data disk that survives resets
	# (kernel.org, v1.47.4, sha256 checked against the signed sha256sums.asc)
	E=/br/beat-linux/e2fsprogs
	T=/br/dl/e2fsprogs/e2fsprogs-1.47.4.tar.xz
	if [ ! -f "$T" ]; then
		mkdir -p /br/dl/e2fsprogs
		cp $W/build/dl/e2fsprogs-1.47.4.tar.xz "$T"
	fi
	echo "fd5bf388cbdbe006a3d3b318d983b2948382440acc85a87f1e7d108653e8db0b  $T" | sha256sum -c -
	if [ ! -d "$E" ]; then
		mkdir -p "$E"
		tar -xJf "$T" -C "$E" --strip-components=1
	fi
	cd "$E"
	# musl has 64-bit off_t and lseek64 only as a macro: tell configure, or it builds a raw-syscall llseek
	[ -f Makefile ] || ac_cv_func_lseek64=yes ./configure -q --host=riscv32-buildroot-linux-musl CC=${X}gcc \
		CFLAGS="$SM -D_LARGEFILE64_SOURCE" LDFLAGS="$SMLD" AR=${X}gcc-ar RANLIB=${X}gcc-ranlib \
		--disable-nls --disable-shared --disable-fuse2fs --disable-defrag --disable-imager \
		--disable-debugfs --disable-uuidd --disable-tdb --disable-backtrace --disable-e2initrd-helper \
		--without-libarchive --without-pthread
	make -s -j"$J" libs > "$B/e2fsprogs.log" 2>&1 || { tail -20 "$B/e2fsprogs.log"; exit 1; }
	make -s -j"$J" -C misc mke2fs >> "$B/e2fsprogs.log" 2>&1 || { tail -20 "$B/e2fsprogs.log"; exit 1; }
	make -s -j"$J" -C e2fsck e2fsck >> "$B/e2fsprogs.log" 2>&1 || { tail -20 "$B/e2fsprogs.log"; exit 1; }
	${X}strip -o "$B/mke2fs" misc/mke2fs
	${X}strip -o "$B/e2fsck" e2fsck/e2fsck
	ls -l "$B/mke2fs" "$B/e2fsck"
	cd $W
	;;
dropbear)
	# SSH: dropbear 2026.94 (the release Buildroot pins; sha256 from its dropbear.hash),
	# one static binary for the server, the client (dbclient/ssh), dropbearkey and scp
	D=/br/beat-linux/dropbear
	T=$W/build/dl/dropbear-2026.94.tar.bz2
	echo "e098034a843699200c8c977a991fff73159735bf795d5f72ef672c41a6b1ae81  $T" | sha256sum -c -
	if [ ! -d "$D" ]; then
		mkdir -p "$D"
		tar -xjf "$T" -C "$D" --strip-components=1
	fi
	cd "$D"
	cat > localoptions.h <<'OPT'
#define DROPBEAR_X11FWD 0
#define DEFAULT_PATH "/bin:/sbin:/usr/bin:/usr/sbin"
#define DROPBEAR_SVR_PASSWORD_AUTH 1
#define DROPBEAR_SVR_PUBKEY_AUTH 1
#define SFTPSERVER_PATH "/usr/libexec/sftp-server"
OPT
	[ -f Makefile ] || ./configure -q --host=riscv32-buildroot-linux-musl CC=${X}gcc CFLAGS="$SM" \
		LDFLAGS="$SMLD" AR=${X}gcc-ar RANLIB=${X}gcc-ranlib --enable-static --disable-zlib --disable-lastlog --disable-utmp --disable-utmpx \
		--disable-wtmp --disable-wtmpx --disable-pututline --disable-pututxline --disable-harden
	make -s -j"$J" PROGRAMS="dropbear dbclient dropbearkey scp" MULTI=1 STATIC=1 > "$B/dropbear.log" 2>&1 ||
		{ tail -20 "$B/dropbear.log"; exit 1; }
	${X}strip -o "$B/dropbearmulti" dropbearmulti
	ls -l "$B/dropbearmulti"
	cd $W
	;;
tls)
	# HTTPS: curl 8.22.0 (static) on mbedTLS 3.6.7, and the CA bundle from Mozilla's certdata
	# (Debian's ca-certificates 20260816+nmu1); sha256s from Buildroot's .hash files
	T=/br/beat-linux/tls
	S=$T/sysroot
	MT=$W/build/dl/mbedtls-3.6.7.tar.bz2
	CT=/br/dl/libcurl/curl-8.22.0.tar.xz
	CA=/br/dl/ca-certificates/ca-certificates_20260816+nmu1.tar.xz
	sha256sum -c - <<SUMS
a7e8bcbec0e6f761b4af24f25677626b35f762f68eef79c08677a363212d11f6  $MT
f7ef3ae8a22e521f289803fe93543eb64c329b58aa73a9e224dfd915a2a5f4f7  $CT
914416a1e44a25733aff51092fe4e27fdec1c9f6e8d1db0b8364922486153134  $CA
SUMS
	mkdir -p $T $S
	# C: no unwind tables (.eh_frame was 92 KB of curl); link-time optimization
	# (another 37 KB).  A new choice here needs rm -rf $T (both are built once)
	TLS_CFLAGS="-Os -flto -ffunction-sections -fdata-sections -fno-asynchronous-unwind-tables -fno-unwind-tables"
	if [ ! -f $S/lib/libmbedtls.a ]; then
		rm -rf $T/mbedtls && mkdir -p $T/mbedtls && tar -xjf $MT -C $T/mbedtls --strip-components=1
		# a TLS 1.2/1.3 client only: no DTLS, server, PSK/DHE key exchanges, legacy
		# ciphers and curves, certificate writing or self-tests (the root's space)
		for o in SSL_PROTO_DTLS SSL_DTLS_ANTI_REPLAY SSL_DTLS_HELLO_VERIFY SSL_DTLS_CLIENT_PORT_REUSE \
			SSL_DTLS_CONNECTION_ID SSL_DTLS_SRTP SSL_COOKIE_C SSL_SRV_C SSL_TICKET_C SSL_RENEGOTIATION \
			SSL_CONTEXT_SERIALIZATION SSL_TLS1_3_COMPATIBILITY_MODE \
			KEY_EXCHANGE_PSK_ENABLED KEY_EXCHANGE_DHE_PSK_ENABLED KEY_EXCHANGE_ECDHE_PSK_ENABLED \
			KEY_EXCHANGE_RSA_PSK_ENABLED KEY_EXCHANGE_DHE_RSA_ENABLED KEY_EXCHANGE_ECDH_ECDSA_ENABLED \
			KEY_EXCHANGE_ECDH_RSA_ENABLED KEY_EXCHANGE_ECJPAKE_ENABLED KEY_EXCHANGE_RSA_ENABLED \
			SSL_TLS1_3_KEY_EXCHANGE_MODE_PSK_ENABLED SSL_TLS1_3_KEY_EXCHANGE_MODE_EPHEMERAL_ENABLED \
			SSL_EARLY_DATA ECJPAKE_C DHM_C ARIA_C CAMELLIA_C DES_C CCM_C NIST_KW_C CMAC_C RIPEMD160_C \
			SHA3_C LMS_C PKCS7_C PKCS12_C GENPRIME X509_CSR_PARSE_C X509_CSR_WRITE_C X509_CRT_WRITE_C \
			X509_CREATE_C PEM_WRITE_C PK_WRITE_C SELF_TEST DEBUG_C VERSION_FEATURES TIMING_C ERROR_C \
			ECP_DP_SECP192R1_ENABLED ECP_DP_SECP224R1_ENABLED ECP_DP_SECP192K1_ENABLED \
			ECP_DP_SECP224K1_ENABLED ECP_DP_SECP256K1_ENABLED ECP_DP_BP256R1_ENABLED \
			ECP_DP_BP384R1_ENABLED ECP_DP_BP512R1_ENABLED ECP_DP_CURVE448_ENABLED; do
			python3 $T/mbedtls/scripts/config.py -f $T/mbedtls/include/mbedtls/mbedtls_config.h unset MBEDTLS_$o
		done
		# TLS 1.3 key exchange: ephemeral (ECDHE) only
		python3 $T/mbedtls/scripts/config.py -f $T/mbedtls/include/mbedtls/mbedtls_config.h \
			set MBEDTLS_SSL_TLS1_3_KEY_EXCHANGE_MODE_EPHEMERAL_ENABLED
		make -s -C $T/mbedtls/library -j"$J" CC=${X}gcc AR=${X}gcc-ar CFLAGS="$TLS_CFLAGS" \
			libmbedcrypto.a libmbedx509.a libmbedtls.a > "$B/tls.log" 2>&1 || { tail -20 "$B/tls.log"; exit 1; }
		mkdir -p $S/lib $S/include
		cp $T/mbedtls/library/*.a $S/lib/
		cp -r $T/mbedtls/include/mbedtls $T/mbedtls/include/psa $S/include/
	fi
	if [ ! -f $T/curl/src/curl ]; then
		rm -rf $T/curl && mkdir -p $T/curl && tar -xJf $CT -C $T/curl --strip-components=1
		cd $T/curl
		./configure -q --host=riscv32-buildroot-linux-musl CC=${X}gcc \
			CFLAGS="$TLS_CFLAGS" LDFLAGS="-static -flto -Os -Wl,--gc-sections" \
			AR=${X}gcc-ar RANLIB=${X}gcc-ranlib \
			--disable-shared --enable-static --with-mbedtls=$S --without-zlib --without-brotli \
			--without-zstd --without-libpsl --without-nghttp2 --without-libidn2 --without-libssh2 \
			--disable-ldap --disable-ldaps --disable-rtsp --disable-dict --disable-telnet --disable-tftp \
			--disable-pop3 --disable-imap --disable-smb --disable-smtp --disable-gopher --disable-mqtt \
			--disable-ftp --disable-file --disable-manual --disable-docs --disable-ipv6 --disable-ntlm \
			--disable-threaded-resolver --disable-unix-sockets --disable-websockets \
			--disable-alt-svc --disable-hsts --disable-netrc --disable-aws --disable-kerberos-auth \
			--disable-negotiate-auth --disable-doh --disable-headers-api --disable-bindlocal \
			--disable-get-easy-options --disable-libcurl-option --without-gssapi \
			--disable-verbose --disable-digest-auth --disable-sha512-256 --disable-ipfs \
			--disable-mqtt --disable-dateparse \
			--with-ca-bundle=/etc/ssl/certs/ca-certificates.crt --without-ca-path >> "$B/tls.log" 2>&1 ||
			{ tail -30 "$B/tls.log"; exit 1; }
		make -s -j"$J" curl_LDFLAGS=-all-static >> "$B/tls.log" 2>&1 || { tail -20 "$B/tls.log"; exit 1; }
		cd $W
	fi
	${X}strip -o "$B/curl" $T/curl/src/curl
	rm -rf $T/ca && mkdir -p $T/ca && tar -xJf $CA -C $T/ca --strip-components=1
	python3 $W/scripts/certdata2bundle.py $T/ca/mozilla/certdata.txt > "$B/ca-certificates.crt"
	ls -l "$B/curl" "$B/ca-certificates.crt"
	;;
bt)
	# Bluetooth tools: BlueZ 5.86's hciconfig, hcitool, l2ping and rfcomm (sha256 from
	# Buildroot's bluez5_utils.hash).  BlueZ's configure wants glib and D-Bus for
	# everything, so these four are compiled directly (they need only BlueZ's lib) into
	# one static binary that dispatches on its name (rootfs/bt-multi.c), with our
	# beat-bt (rootfs/beat-bt.c: power, scan, visible through the kernel's mgmt API)
	BZT=/br/dl/bluez5_utils/bluez-5.86.tar.xz
	echo "99f144540c6070591e4c53bcb977eb42664c62b7b36cb35a29cf72ded339621d  $BZT" | sha256sum -c -
	BZ=/br/beat-linux/bluez
	rm -rf $BZ && mkdir -p $BZ/o && tar -xJf $BZT -C $BZ --strip-components=1
	printf '#define VERSION "5.86"\n#define STORAGEDIR "/var/lib/bluetooth"\n' > $BZ/config.h
	F="$SM -DHAVE_CONFIG_H -I$BZ -I$BZ/lib"
	for t in hciconfig hcitool l2ping rfcomm; do
		${X}gcc $F -Dmain=${t}_main -c $BZ/tools/$t.c -o $BZ/o/$t.o
	done
	for c in lib/bluetooth/bluetooth.c lib/bluetooth/hci.c src/textfile.c src/shared/util.c src/oui.c; do
		${X}gcc $F -c $BZ/$c -o $BZ/o/$(basename $c .c).o
	done
	${X}gcc $F -c $W/rootfs/bt-multi.c -o $BZ/o/bt-multi.o
	${X}gcc $SM -Wall -c $W/rootfs/beat-bt.c -o $BZ/o/beat-bt.o
	${X}gcc $SMLD -o $BZ/bt-multi $BZ/o/*.o
	${X}strip -o "$B/bt-multi" $BZ/bt-multi
	ls -l "$B/bt-multi"
	;;
net)
	# M8 tools, static (LTO, no unwind tables, as curl): nft (nftables 1.1.4 on libnftnl
	# 1.3.0 and libmnl 1.0.5, mini-gmp, no CLI/JSON), wg (wireguard-tools), the SFTP
	# server (gesftpserver 2), mdnsd 1.1 (beatnux.local), the GPIO tools (libgpiod 2.3.1).
	# sha256s from Buildroot's .hash files
	sha256sum -c - <<SUMS
274b9b919ef3152bfb3da3a13c950dd60d6e2bcd54230ffeca298d03b40d0525  /br/dl/libmnl/libmnl-1.0.5.tar.bz2
0f4be47a8bb8b77a350ee58cbd4b5fae6260ad486a527706ab15cfe1dd55a3c4  /br/dl/libnftnl/libnftnl-1.3.0.tar.xz
3444f0012af0472399eeae89a758b9c6dc5f311f6c67a48988fa1600fc4bac86  /br/dl/nftables/nftables-1.1.4.tar.xz
af459827b80bfd31b83b08077f4b5843acb7d18ad9a33a2ef532d3090f291fbf  /br/dl/wireguard-tools/wireguard-tools-1.0.20260223.tar.xz
b18b10405ef2b05c45450aafd6803f69efb4d2138e4e07fd186c1618027ee169  /br/dl/gesftpserver/sftpserver-2.tar.gz
b3f242415b2f29c510e709c862126ecab09d77e8dc1eecf1aefef879bce29003  /br/dl/mdnsd/mdnsd-1.1.tar.gz
e3a358a90a9204ff16f92b6f4028ed91460b1926f10589eb54b3566484650a30  /br/dl/libgpiod2/libgpiod-2.3.1.tar.xz
SUMS
	N=/br/beat-linux/net
	NS=$N/sysroot
	NCF="$SM"
	NLD="$SMLD"
	export PKG_CONFIG_PATH=$NS/lib/pkgconfig PKG_CONFIG_LIBDIR=$NS/lib/pkgconfig
	NL="$B/net.log"
	: > "$NL"
	unpack() { rm -rf $N/$1 && mkdir -p $N/$1 && tar -xf $2 -C $N/$1 --strip-components=1 && cd $N/$1; }
	cfg() {
		./configure -q --host=riscv32-buildroot-linux-musl --prefix=$NS CC=${X}gcc AR=${X}gcc-ar \
			RANLIB=${X}gcc-ranlib CFLAGS="$NCF" LDFLAGS="$NLD" --disable-shared --enable-static "$@" \
			>> "$NL" 2>&1 || { tail -30 "$NL"; exit 1; }
	}
	mk() { make -s -j"$J" "$@" >> "$NL" 2>&1 || { tail -30 "$NL"; exit 1; }; }
	mkdir -p $N
	if [ ! -f $NS/lib/libnftnl.a ]; then
		unpack libmnl /br/dl/libmnl/libmnl-1.0.5.tar.bz2 && cfg && mk install
		unpack libnftnl /br/dl/libnftnl/libnftnl-1.3.0.tar.xz && cfg && mk install
	fi
	if [ ! -f $N/nftables/src/nft ]; then
		unpack nftables /br/dl/nftables/nftables-1.1.4.tar.xz
		# (the toolchain's sysroot has shared libmnl/libnftnl: name our archives)
		cfg --with-mini-gmp --without-cli --without-json --without-xtables --disable-man-doc \
			LIBMNL_CFLAGS=-I$NS/include LIBMNL_LIBS=$NS/lib/libmnl.a \
			LIBNFTNL_CFLAGS=-I$NS/include LIBNFTNL_LIBS="$NS/lib/libnftnl.a $NS/lib/libmnl.a"
		# libtool leaves the two archives out of nft's link: link it here
		mk src/libnftables.la src/main.o
		${X}gcc $NCF $NLD -o src/nft src/main.o src/.libs/libnftables.a $NS/lib/libnftnl.a \
			$NS/lib/libmnl.a >> "$NL" 2>&1 || { tail -30 "$NL"; exit 1; }
	fi
	if [ ! -f $N/wg/src/wg ]; then
		unpack wg /br/dl/wireguard-tools/wireguard-tools-1.0.20260223.tar.xz
		# (in the environment: its Makefile adds its own flags to them)
		CC=${X}gcc CFLAGS="$NCF" LDFLAGS="$NLD" mk -C src wg
	fi
	if [ ! -f $N/sftp/gesftpserver ]; then
		# (C17: its getopt.h declares getopt() old-style, an error in C23)
		# (with our pass-through iconv, rootfs/iconv-utf8.c, before libc)
		unpack sftp /br/dl/gesftpserver/sftpserver-2.tar.gz
		${X}gcc $NCF -Wall -c $W/rootfs/iconv-utf8.c -o iconv-utf8.o
		cfg CFLAGS="$NCF -std=gnu17" LIBS=$N/sftp/iconv-utf8.o && mk
	fi
	if [ ! -f $N/mdnsd/src/mdnsd ]; then
		unpack mdnsd /br/dl/mdnsd/mdnsd-1.1.tar.gz && cfg --without-systemd && mk LDFLAGS="$NLD -all-static"
	fi
	if [ ! -f $N/gpiod/gpio-multi ]; then
		# (2.3 builds with meson; the library and tools are a few files: compiled
		# here, the tools into one binary like bt-multi)
		unpack gpiod /br/dl/libgpiod2/libgpiod-2.3.1.tar.xz
		GF="$NCF -D_GNU_SOURCE -DGPIOD_VERSION_STR=\"2.3.1\" -DGPIOD_API_VERSION_STR=\"2.2.1\" -Iinclude -Ilib -Itools"
		mkdir -p o
		for f in lib/*.c tools/tools-common.c tools/gpiotools.c; do
			${X}gcc $GF -c $f -o o/$(basename $f .c).o >> "$NL" 2>&1 || { tail -30 "$NL"; exit 1; }
		done
		for t in gpiodetect gpioinfo gpioget gpioset gpiomon gpionotify; do
			${X}gcc $GF -Dmain=${t}_main -c tools/$t.c -o o/t-$t.o >> "$NL" 2>&1 || { tail -30 "$NL"; exit 1; }
		done
		${X}gcc $NCF $NLD -o gpio-multi $W/rootfs/gpio-multi.c o/*.o >> "$NL" 2>&1 || { tail -30 "$NL"; exit 1; }
	fi
	cd $W
	${X}strip -o "$B/nft" $N/nftables/src/nft
	${X}strip -o "$B/wg" $N/wg/src/wg
	${X}strip -o "$B/sftp-server" $N/sftp/gesftpserver
	${X}strip -o "$B/mdnsd" $N/mdnsd/src/mdnsd
	${X}strip -o "$B/gpio-multi" $N/gpiod/gpio-multi
	ls -l "$B/nft" "$B/wg" "$B/sftp-server" "$B/mdnsd" "$B/gpio-multi"
	;;
fastfetch)
	# fastfetch 2.70.0 (github.com/fastfetch-cli, approved 2026-12-07; sha256 below),
	# static, every optional library off: no GPU/X/Wayland/D-Bus, no image logos
	FF=/br/beat-linux/fastfetch
	echo "8aa01bd3faff2be1d94f231d76489ce6d9f781f51f6e93eafe82359d6d8669af  /br/dl/fastfetch/fastfetch-2.70.0.tar.gz" | sha256sum -c -
	rm -rf $FF && mkdir -p $FF/src $FF/build
	tar xzf /br/dl/fastfetch/fastfetch-2.70.0.tar.gz -C $FF/src --strip-components=1
	# only the Linux logos (Beatnux shows Tux): the other ~2.4 MB of ASCII art
	# becomes one blank line each (the per-letter tables that name them stay valid)
	find $FF/src/src/logo/ascii -name '*.txt' ! -name 'linux.txt' ! -name 'linux_small.txt' \
		-exec sh -c 'for f; do echo > "$f"; done' sh {} +
	# no modules for desktops, GPUs, media or pointing devices this board lacks, and
	# none that ask outside servers (Weather: wttr.in, PublicIP)
	OFF=""
	for m in WEATHER PUBLICIP MEDIA PLAYER WALLPAPER WM WMTHEME DE THEME ICONS FONT CURSOR TERMINALFONT \
		TERMINALTHEME MONITOR DISPLAY BRIGHTNESS CAMERA GAMEPAD KEYBOARD MOUSE SOUND OPENCL OPENGL VULKAN \
		GPU ZPOOL BTRFS TPM BOOTMGR LM PACKAGES BLUETOOTH EDITOR CODEC; do OFF="$OFF -DMODULE_DISABLE_$m=ON"; done
	for o in VULKAN WAYLAND XCB_RANDR XRANDR DRM VADRM VAX11 VDPAU GIO DCONF EET DBUS SQLITE3 RPM EGL GLX \
		OPENCL FREETYPE ELF THREADS IMAGE_LOGO ZLIB LUA LIBZFS LTO; do OFF="$OFF -DENABLE_$o=OFF"; done
	cmake -S $FF/src -B $FF/build -G Ninja -DCMAKE_SYSTEM_NAME=Linux -DCMAKE_SYSTEM_PROCESSOR=riscv32 \
		-DCMAKE_C_COMPILER=${X}gcc -DCMAKE_AR=$(command -v ${X}gcc-ar) -DCMAKE_RANLIB=$(command -v ${X}gcc-ranlib) \
		-DCMAKE_BUILD_TYPE=MinSizeRel -DCMAKE_C_FLAGS_MINSIZEREL="$SM -DNDEBUG" \
		-DCMAKE_EXE_LINKER_FLAGS="$SMLD" -DIS_MUSL=ON -DBUILD_FLASHFETCH=OFF -DBUILD_TESTS=OFF \
		-DSET_TWEAK=OFF -DINSTALL_LICENSE=OFF $OFF > $FF/cmake.log 2>&1 || { tail -30 $FF/cmake.log; exit 1; }
	ninja -C $FF/build fastfetch > $FF/build.log 2>&1 || { grep -B2 -A6 -m3 "error" $FF/build.log; exit 1; }
	${X}strip -o "$B/fastfetch" $FF/build/fastfetch
	ls -l "$B/fastfetch"
	;;
iperf3)
	# iperf3 3.21 (Buildroot's tarball; sha256 from its iperf3.hash): static, no
	# OpenSSL (iperf3 uses it only for its optional authentication), no SCTP
	IP=/br/beat-linux/iperf3
	echo "656e4405ebd620121de7ceca3eaf43a88f79ea1b857d041a6a0b1314801acdd8  /br/dl/iperf3/iperf-3.21.tar.gz" | sha256sum -c -
	rm -rf $IP && mkdir -p $IP
	tar xzf /br/dl/iperf3/iperf-3.21.tar.gz -C $IP --strip-components=1
	cd $IP
	./configure --host=riscv32-buildroot-linux-musl CC=${X}gcc AR=${X}gcc-ar RANLIB=${X}gcc-ranlib \
		CFLAGS="$SM" LDFLAGS="$SMLD" --without-openssl --disable-shared --enable-static --enable-static-bin \
		ac_cv_header_netinet_sctp_h=no > build.log 2>&1 || { tail -30 build.log; exit 1; }
	# the iperf3 program only (its test programs do not link statically)
	# (libatomic, for 64-bit atomics on rv32, by its .a: libtool's .la points at the .so)
	make -s -j"$J" -C src iperf3 LIBS="-lpthread $(${X}gcc -print-file-name=libatomic.a)" >> build.log 2>&1 || { tail -30 build.log; exit 1; }
	${X}strip -o "$B/iperf3" src/iperf3
	cd $W
	ls -l "$B/iperf3"
	;;
openssl)
	# OpenSSL 3.6.5 (Buildroot's tarball; sha256 from its libopenssl.hash): the
	# openssl command only, static; no engines, loadable modules or legacy ciphers
	OS=/br/beat-linux/openssl
	echo "a2157c2830efdec3788939b00c9b0638306d3f0bbb76dc4832ee503bb397df98  /br/dl/libopenssl/openssl-3.6.5.tar.gz" | sha256sum -c -
	rm -rf $OS && mkdir -p $OS
	tar xzf /br/dl/libopenssl/openssl-3.6.5.tar.gz -C $OS --strip-components=1
	cd $OS
	CC=${X}gcc AR=${X}gcc-ar RANLIB=${X}gcc-ranlib ./Configure linux-generic32 no-shared no-module \
		no-engine no-dso no-tests no-docs no-legacy no-afalgeng no-async no-comp no-srp no-ssl3 \
		-Os -flto -ffunction-sections -fdata-sections -fno-asynchronous-unwind-tables -fno-unwind-tables \
		-static -Wl,--gc-sections --prefix=/usr --openssldir=/etc/ssl > build.log 2>&1 || { tail -30 build.log; exit 1; }
	make -s -j"$J" build_programs >> build.log 2>&1 || { tail -30 build.log; exit 1; }
	${X}strip -o "$B/openssl" apps/openssl
	cd $W
	ls -l "$B/openssl"
	;;
desk)
	# Mainframe, the desktop (desk/): one program with the shell and its apps,
	# drawing with LVGL v9.6.0 (github.com/lvgl/lvgl; sha256 below).
	# LVGL is built once into a static library, again when desk/lv_conf.h or
	# its flags change.  -O2, not -Os: drawing is where the time goes
	LV=/br/beat-linux/lvgl
	LVFLAGS="${SM%%-Os*}-O2${SM#*-Os}"
	if [ ! -f $LV/liblvgl.a ] || [ $W/desk/lv_conf.h -nt $LV/liblvgl.a ] ||
	   [ "$(cat $LV/flags 2>/dev/null)" != "$LVFLAGS" ]; then
		echo "b20ee3acc1bba13c62d854f9ebd62e4c51e0b443b1e0225892e86442defa84df  /br/dl/lvgl/lvgl-9.6.0.tar.gz" | sha256sum -c -
		rm -rf $LV && mkdir -p $LV/obj
		tar xzf /br/dl/lvgl/lvgl-9.6.0.tar.gz -C $LV --strip-components=1 \
			lvgl-9.6.0/src lvgl-9.6.0/include lvgl-9.6.0/lvgl.h lvgl-9.6.0/LICENCE.txt
		find $LV/src -name '*.c' > $LV/files
		# (the ones our lv_conf.h leaves out compile to nothing)
		i=0
		while read -r f; do
			i=$((i + 1))
			echo "${X}gcc $LVFLAGS -w -DLV_CONF_INCLUDE_SIMPLE -I$W/desk -I$LV -c $f -o $LV/obj/$i.o"
		done < $LV/files > $LV/cmds
		xargs -P "$J" -I{} sh -c '{}' < $LV/cmds > $LV/build.log 2>&1 || { grep -m5 -A3 error $LV/build.log; exit 1; }
		${X}gcc-ar rcs $LV/liblvgl.a $LV/obj/*.o
		echo "$LVFLAGS" > $LV/flags
	fi
	# Lua 5.5.1 (www.lua.org/ftp, approved; sha256 as lua.org lists it), in
	# mainframe too: Lua apps and games (beat-lua) and the lua command share
	# one copy.  -Os, but the interpreter's loop and tables at -O2: games run
	# Lua every frame
	LU=/br/beat-linux/lua
	if [ ! -f $LU/liblua.a ] || [ "$(cat $LU/flags 2>/dev/null)" != "$SM $LVFLAGS" ]; then
		echo "1c4b4068d67061f2a2231ad2b5422e77acea1487ea9890f6320af614f4373dce  /br/dl/lua/lua-5.5.1.tar.gz" | sha256sum -c -
		rm -rf $LU && mkdir -p $LU
		tar xzf /br/dl/lua/lua-5.5.1.tar.gz -C $LU --strip-components=1
		for f in lvm ltable; do
			${X}gcc $LVFLAGS -DLUA_USE_POSIX -c $LU/src/$f.c -o $LU/src/$f.o
		done
		make -s -C $LU/src CC=${X}gcc CFLAGS="$SM -DLUA_USE_POSIX" AR="${X}gcc-ar rcu" \
			RANLIB=${X}gcc-ranlib liblua.a > $LU/build.log 2>&1 || { tail -30 $LU/build.log; exit 1; }
		# the lua command, its main() renamed for mainframe's table
		${X}gcc $SM -DLUA_USE_POSIX -Dmain=lua_main -c $LU/src/lua.c -o $LU/lua_main.o
		cp $LU/src/liblua.a $LU/liblua.a
		echo "$SM $LVFLAGS" > $LU/flags
	fi
	${X}gcc $SM $SMLD -Wall -Wextra -Wno-unused-parameter -DLV_CONF_INCLUDE_SIMPLE -I$W/desk -I$LV -I$LU/src \
		-o "$B/mainframe" $W/desk/main.c $W/desk/shell.c $W/desk/app.c $W/desk/term.c \
		$W/desk/kit.c $W/desk/ui.c $W/desk/settings.c $W/desk/files.c $W/desk/lua.c $W/desk/wallpaper.c $W/desk/beats_sys.c $W/desk/beats_ui.c $W/desk/beats_logo.c $W/rootfs/wlan.c \
		$LU/lua_main.o $LV/liblvgl.a $LU/liblua.a -lutil -lm
	${X}strip "$B/mainframe"
	ls -l "$B/mainframe"
	;;
rootfs)
	# the root file system: squashfs, served by hart 0 as /dev/vda
	R=/br/beat-linux/rootfs
	rm -rf "$R"
	# rom, overlay, mnt: init's overlay root (the squashfs, the flash's UBIFS, the merge)
	for d in bin sbin usr/bin usr/sbin etc etc/dropbear dev proc sys root tmp data rom overlay mnt; do
		mkdir -p "$R/$d"
	done
	chmod 1777 "$R/tmp"
	chmod 700 "$R/root" "$R/etc/dropbear"
	install -m 755 "$B/busybox" "$R/bin/busybox"
	install -m 755 $W/rootfs/init "$R/init"
	install -m 644 $W/rootfs/profile "$R/etc/profile"
	install -m 644 $W/rootfs/fstab "$R/etc/fstab"
	install -m 755 $W/rootfs/beat-install "$R/bin/beat-install"
	install -m 755 $W/rootfs/beat-wifi "$R/bin/beat-wifi"
	install -m 755 $W/rootfs/beat-clock "$R/bin/beat-clock"
	mkdir -p "$R/usr/share/udhcpc"
	install -m 755 $W/rootfs/udhcpc.script "$R/usr/share/udhcpc/default.script"
	ln -sf /tmp/resolv.conf "$R/etc/resolv.conf"
	# SSH; the root is writable (an overlay on the flash): passwd, the host
	# keys (/etc/dropbear) and /root/.ssh are ordinary files
	# HTTPS (curl on mbedTLS) and the CA bundle
	install -m 755 "$B/curl" "$R/usr/bin/curl"
	mkdir -p "$R/etc/ssl/certs"
	install -m 644 "$B/ca-certificates.crt" "$R/etc/ssl/certs/ca-certificates.crt"
	# Bluetooth: BlueZ's small tools (one binary); Linux is the host, hart 0 the controller
	install -m 755 "$B/bt-multi" "$R/usr/bin/bt-multi"
	for p in beat-bt hciconfig hcitool l2ping rfcomm; do
		ln -sf bt-multi "$R/usr/bin/$p"
	done
	# M8: firewall + NAT (nft), WireGuard (wg; wg0 is made with "ip link add wg0
	# type wireguard"), SFTP for dropbear, mDNS (beatnux.local), the J7 header's GPIO
	install -m 755 "$B/nft" "$R/usr/sbin/nft"
	install -m 755 "$B/wg" "$R/usr/bin/wg"
	mkdir -p "$R/usr/libexec" "$R/etc/mdns.d" "$R/var"
	ln -sf /tmp "$R/var/run"	# (pid files)
	install -m 644 $W/rootfs/ssh.service "$R/etc/mdns.d/ssh.service"
	install -m 644 $W/rootfs/sftp-ssh.service "$R/etc/mdns.d/sftp-ssh.service"
	install -m 644 $W/rootfs/nftables.example "$R/etc/nftables.example"
	install -m 755 "$B/sftp-server" "$R/usr/libexec/sftp-server"
	install -m 755 "$B/mdnsd" "$R/usr/sbin/mdnsd"
	install -m 755 "$B/gpio-multi" "$R/usr/bin/gpio-multi"
	for p in gpiodetect gpioinfo gpioget gpioset gpiomon gpionotify; do
		ln -sf gpio-multi "$R/usr/bin/$p"
	done
	# the board as a USB keyboard (hart 0's USB; rootfs/beat-hid.c)
	${X}gcc $SM $SMLD -Wall -Wextra -o "$B/beat-hid" $W/rootfs/beat-hid.c
	${X}strip "$B/beat-hid"
	install -m 755 "$B/beat-hid" "$R/usr/bin/beat-hid"
	# the USB port as a host: sticks on /media/usb (hart 0's USB host; rootfs/beat-usb.c)
	${X}gcc $SM $SMLD -Wall -Wextra -o "$B/beat-usb" $W/rootfs/beat-usb.c
	${X}strip "$B/beat-usb"
	install -m 755 "$B/beat-usb" "$R/usr/bin/beat-usb"
	mkdir -p "$R/media/usb"
	# the Wi-Fi station through nl80211 (rootfs/beat-wlan.c, wlan.c); DHCP follows
	# wlan0's link (ifplugd runs the action)
	${X}gcc $SM $SMLD -Wall -Wextra -o "$B/beat-wlan" $W/rootfs/beat-wlan.c $W/rootfs/wlan.c
	${X}strip "$B/beat-wlan"
	install -m 755 "$B/beat-wlan" "$R/usr/bin/beat-wlan"
	install -m 755 $W/rootfs/wlan.action "$R/usr/share/udhcpc/wlan.action"
	# init's shells with Ctrl-C working (rootfs/beat-run.c)
	${X}gcc $SM $SMLD -Wall -Wextra -o "$B/beat-run" $W/rootfs/beat-run.c
	${X}strip "$B/beat-run"
	install -m 755 "$B/beat-run" "$R/sbin/beat-run"
	# Mainframe and its apps (build step desk)
	if [ -f "$B/mainframe" ]; then
		install -m 755 "$B/mainframe" "$R/usr/bin/mainframe"
		for p in beat-term beat-files beat-settings beat-lua beat-beats beats lua; do ln -sf mainframe "$R/usr/bin/$p"; done
		# Beats, the AI agent: its Lua (beats/), the app guide it reads, and its
		# user (uid 900: what its commands run as) with a home
		mkdir -p "$R/usr/lib/beats"
		install -m 644 $W/beats/*.lua $W/beats/system.md "$R/usr/lib/beats/"
		install -m 644 $W/docs/lua-apps.md "$R/usr/lib/beats/lua-apps.md"
		mkdir -p "$R/home/beats"
		chmod 700 "$R/home/beats"	# (squashfs is all root: beats setup gives it to uid 900)
		# the Lua apps that come with it (apps/; people's go in /data/apps)
		mkdir -p "$R/usr/share/mainframe/apps"
		cp -R $W/apps/. "$R/usr/share/mainframe/apps/"
	fi
	# fastfetch (build step fastfetch), if built
	[ -f "$B/fastfetch" ] && install -m 755 "$B/fastfetch" "$R/usr/bin/fastfetch"
	# iperf3 (its own step).  The openssl command (1.9 MB of the root)
	# lives on the SD card's data disk instead, /data/bin/openssl (build/openssl);
	# it finds the CA bundle as cert.pem
	for p in iperf3; do [ -f "$B/$p" ] && install -m 755 "$B/$p" "$R/usr/bin/$p"; done
	ln -sf certs/ca-certificates.crt "$R/etc/ssl/cert.pem"
	# what the system is (fastfetch, scripts)
	printf '%s\n' 'NAME="Beatnux"' 'ID=beatnux' 'PRETTY_NAME="Beatnux"' \
		"VERSION_ID=$(sed -n 's/^VERSION = //p;s/^PATCHLEVEL = /./p;s/^SUBLEVEL = /./p' $K/Makefile | tr -d '\n')" \
		> "$R/etc/os-release"
	install -m 755 "$B/dropbearmulti" "$R/usr/sbin/dropbearmulti"
	for p in usr/sbin/dropbear usr/bin/dbclient usr/bin/ssh usr/bin/dropbearkey usr/bin/scp; do
		ln -sf /usr/sbin/dropbearmulti "$R/$p"
	done
	printf 'root:x:0:0:root:/root:/bin/sh\nbeats:x:900:900:Beats (the AI agent):/home/beats:/bin/false\n' > "$R/etc/passwd"
	printf 'root:*:20000:0:99999:7:::\nbeats:!:20000:0:99999:7:::\n' > "$R/etc/shadow"
	printf 'root:x:0:\nbeats:x:900:\n' > "$R/etc/group"
	chmod 600 "$R/etc/shadow"
	grep -v '^/bin/busybox$' "$B/busybox.links" | while read -r p; do
		ln -sf /bin/busybox "$R$p"
	done
	# e2fsprogs' tools replace BusyBox's ext2-only mke2fs
	install -m 755 "$B/mke2fs" "$R/sbin/mke2fs"
	install -m 755 "$B/e2fsck" "$R/sbin/e2fsck"
	ln -sf mke2fs "$R/sbin/mkfs.ext4"
	ln -sf e2fsck "$R/sbin/fsck.ext4"
	rm -f "$B/rootfs.squashfs"
	# busybox stored uncompressed (+240 KB): it is every shell and most commands,
	# and LZ4 decompresses at ~10 MB/s on this core (boot time)
	mksquashfs "$R" "$B/rootfs.squashfs" -all-root -comp lz4 -Xhc -b 128K -noappend -quiet \
		-action "uncompressed@name(busybox)"
	ls -l "$B/rootfs.squashfs"
	;;
kernel)
	cd $K
	# our driver and the link header live in the repo: copy what changed into the tree
	for f in beat-link.c beat-wlan.c beat.h Kconfig Makefile; do
		cmp -s $W/kernel/drivers/beat/$f drivers/soc/beat/$f || cp $W/kernel/drivers/beat/$f drivers/soc/beat/$f
	done
	cmp -s $W/include/beat_link.h drivers/soc/beat/beat_link.h || cp $W/include/beat_link.h drivers/soc/beat/beat_link.h
	if [ ! -f "$KO/.config" ] || [ $W/kernel/beat.config -nt "$KO/.config" ]; then
		make -s O="$KO" ARCH=riscv CROSS_COMPILE=$X allnoconfig
		scripts/kconfig/merge_config.sh -m -O "$KO" "$KO/.config" $W/kernel/beat.config >/dev/null
		make -s O="$KO" ARCH=riscv CROSS_COMPILE=$X olddefconfig
		for o in $(grep '^CONFIG_' $W/kernel/beat.config | cut -d= -f1); do
			grep -q "^$o=" "$KO/.config" || echo "warning: $o did not stick"
		done
		for o in $(grep '^# CONFIG_.* is not set' $W/kernel/beat.config | awk '{print $2}'); do
			grep -q "^$o=" "$KO/.config" && echo "warning: $o is still set"
		done
	fi
	make -s O="$KO" ARCH=riscv CROSS_COMPILE=$X -j"$J" Image
	cp "$KO/arch/riscv/boot/Image" "$B/Image"
	ls -l "$B/Image"
	cd $W
	;;
*)
	echo "unknown step $step"; exit 1 ;;
esac
done
