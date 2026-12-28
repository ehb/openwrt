# Copyright (C) 2006-2014 OpenWrt.org
# Copyright (C) 2006 Fokus Fraunhofer <carsten.tittel@fokus.fraunhofer.de>
# Copyright (C) 2010 Vertical Communications


debug () {
	${DEBUG:-:} "$@"
}

# newline
N="
"

_C=0
NO_EXPORT=1
LOAD_STATE=1
LIST_SEP=" "

# check for valid hexdump and strip common separators and leading/trailing blanks
# input can be single- or multi-line, separators can be none, dash, colon or one or more spaces/tabs
hexdump_2hex() {
	[ -z "$1" ] && return
	echo -n "$1" | tr '\nA-F' ' a-f' | sed -nr '/^\s*[0-9a-f]{2}((\s+|[:-]?)[0-9a-f]{2})*\s*$/s/[[:space:]:-]*//pg'
}

# xor multiple hex values of the same length
xor() {
	local val
	local ret="0x$1"
	local retlen=${#1}

	shift
	while [ -n "$1" ]; do
		val="0x$1"
		ret=$((ret ^ val))
		shift
	done

	printf "%0${retlen}x" "$ret"
}

data_2bin() {
	local data=$1
	local len=${#1}
	local bin_data

	for i in $(seq 0 2 $(($len - 1))); do
		bin_data="${bin_data}\x${data:i:2}"
	done

	echo -ne $bin_data
}

data_2xor_val() {
	local data=$1
	local len=${#1}
	local xor_data

	for i in $(seq 0 4 $(($len - 1))); do
		xor_data="${xor_data}${data:i:4} "
	done

	echo -n ${xor_data:0:-1}
}

append() {
	local var="$1"
	local value="$2"
	local sep="${3:- }"

	eval "export ${NO_EXPORT:+-n} -- \"$var=\${$var:+\${$var}\${value:+\$sep}}\$value\""
}

prepend() {
	local var="$1"
	local value="$2"
	local sep="${3:- }"

	eval "export ${NO_EXPORT:+-n} -- \"$var=\$value\${$var:+\${sep}\${$var}}\""
}

list_contains() {
	local var="$1"
	local str="$2"
	local val

	eval "val=\" \${$var} \""
	[ "${val%% $str *}" != "$val" ]
}

config_load() {
	[ -n "$IPKG_INSTROOT" ] && return 0
	uci_load "$@"
}

reset_cb() {
	config_cb() { return 0; }
	option_cb() { return 0; }
	list_cb() { return 0; }
}
reset_cb

package() {
	return 0
}

config () {
	local cfgtype="$1"
	local name="$2"

	export ${NO_EXPORT:+-n} CONFIG_NUM_SECTIONS=$((CONFIG_NUM_SECTIONS + 1))
	name="${name:-cfg$CONFIG_NUM_SECTIONS}"
	append CONFIG_SECTIONS "$name"
	export ${NO_EXPORT:+-n} CONFIG_SECTION="$name"
	config_set "$CONFIG_SECTION" "TYPE" "${cfgtype}"
	[ -n "$NO_CALLBACK" ] || config_cb "$cfgtype" "$name"
}

option () {
	local varname="$1"; shift
	local value="$*"

	config_set "$CONFIG_SECTION" "${varname}" "${value}"
	[ -n "$NO_CALLBACK" ] || option_cb "$varname" "$*"
}

list() {
	local varname="$1"; shift
	local value="$*"
	local len

	config_get len "$CONFIG_SECTION" "${varname}_LENGTH" 0
	[ $len = 0 ] && append CONFIG_LIST_STATE "${CONFIG_SECTION}_${varname}"
	len=$((len + 1))
	config_set "$CONFIG_SECTION" "${varname}_ITEM$len" "$value"
	config_set "$CONFIG_SECTION" "${varname}_LENGTH" "$len"
	append "CONFIG_${CONFIG_SECTION}_${varname}" "$value" "$LIST_SEP"
	[ -n "$NO_CALLBACK" ] || list_cb "$varname" "$*"
}

config_unset() {
	config_set "$1" "$2" ""
}

# config_get <variable> <section> <option> [<default>]
# config_get <section> <option>
config_get() {
	case "$2${3:-$1}" in
		*[!A-Za-z0-9_]*) : ;;
		*)
			case "$3" in
				"") eval echo "\"\${CONFIG_${1}_${2}:-\${4}}\"";;
				*)  eval export ${NO_EXPORT:+-n} -- "${1}=\${CONFIG_${2}_${3}:-\${4}}";;
			esac
		;;
	esac
}

# _get_bool <value> [<default>]: into _tmp of the caller, without a subshell
_get_bool() {
	case "$1" in
		1|on|true|yes|enabled) _tmp=1;;
		0|off|false|no|disabled) _tmp=0;;
		*) _tmp="$2";;
	esac
}

# get_bool <value> [<default>]
get_bool() {
	local _tmp
	_get_bool "$@"
	echo -n "$_tmp"
}

# config_get_bool <variable> <section> <option> [<default>]
config_get_bool() {
	local _tmp
	config_get _tmp "$2" "$3" "$4"
	_get_bool "$_tmp" "$4"
	export ${NO_EXPORT:+-n} "$1=$_tmp"
}

config_set() {
	local section="$1"
	local option="$2"
	local value="$3"

	export ${NO_EXPORT:+-n} "CONFIG_${section}_${option}=${value}"
}

config_foreach() {
	local ___function="$1"
	[ "$#" -ge 1 ] && shift
	local ___type="$1"
	[ "$#" -ge 1 ] && shift
	local section cfgtype

	[ -z "$CONFIG_SECTIONS" ] && return 0
	for section in ${CONFIG_SECTIONS}; do
		config_get cfgtype "$section" TYPE
		[ -n "$___type" ] && [ "x$cfgtype" != "x$___type" ] && continue
		eval "$___function \"\$section\" \"\$@\""
	done
}

config_list_foreach() {
	[ "$#" -ge 3 ] || return 0
	local section="$1"; shift
	local option="$1"; shift
	local function="$1"; shift
	local val
	local len
	local c=1

	config_get len "${section}" "${option}_LENGTH"
	[ -z "$len" ] && return 0
	while [ $c -le "$len" ]; do
		config_get val "${section}" "${option}_ITEM$c"
		eval "$function \"\$val\" \"\$@\""
		c="$((c + 1))"
	done
}

# Helpers to install packages and add users. Nearly every script reads this file, few need them: they are read on first use
package_helper() {
	. "$IPKG_INSTROOT/lib/functions/package.sh"
	"$@"
}

default_prerm() { package_helper default_prerm "$@"; }
add_group_and_user() { package_helper add_group_and_user "$@"; }
update_alternatives() { package_helper update_alternatives "$@"; }
default_postinst() { package_helper default_postinst "$@"; }
group_add() { package_helper group_add "$@"; }
group_exists() { package_helper group_exists "$@"; }
group_add_next() { package_helper group_add_next "$@"; }
group_add_user() { package_helper group_add_user "$@"; }
user_add() { package_helper user_add "$@"; }
user_exists() { package_helper user_exists "$@"; }

include() {
	local file

	for file in $(ls $1/*.sh 2>/dev/null); do
		. $file
	done
}

ipcalc() {
	set -- $(ipcalc.sh "$@")
	[ $? -eq 0 ] && export -- "$@"
}

find_mtd_index() {
	local PART="$(grep "\"$1\"" /proc/mtd | awk -F: '{print $1}')"
	local INDEX="${PART##mtd}"

	echo ${INDEX}
}

find_mtd_part() {
	local INDEX=$(find_mtd_index "$1")
	local PREFIX=/dev/mtdblock

	[ -d /dev/mtdblock ] && PREFIX=/dev/mtdblock/
	echo "${INDEX:+$PREFIX$INDEX}"
}

find_mmc_part() {
	local DEVNAME PARTNAME ROOTDEV

	if grep -q "$1" /proc/mtd; then
		echo "" && return 0
	fi

	if [ -n "$2" ]; then
		ROOTDEV="$2"
	else
		ROOTDEV="mmcblk*"
	fi

	for DEVNAME in /sys/block/$ROOTDEV/mmcblk*p*; do
		PARTNAME="$(grep PARTNAME ${DEVNAME}/uevent | cut -f2 -d'=' 2>/dev/null)"
		[ "$PARTNAME" = "$1" ] && echo "/dev/$(basename $DEVNAME)" && return 0
	done
}

board_name() {
	[ -e /tmp/sysinfo/board_name ] && cat /tmp/sysinfo/board_name || echo "generic"
}

cmdline_get_var() {
	local var=$1
	local cmdlinevar tmp

	for cmdlinevar in $(cat /proc/cmdline); do
		tmp=${cmdlinevar##${var}}
		[ "=" = "${tmp:0:1}" ] && echo ${tmp:1}
	done
}

profile_d_retire() {
	local file="/etc/profile.d/$1"
	local hash sum

	[ -f "$file" ] || return 0
	shift

	hash="$(sha256sum "$file")"
	hash="${hash%% *}"

	for sum in "$@"; do
		[ -n "$sum" ] || continue
		case "$hash" in
		"$sum"*)
			rm -f "$file"
			return 0
			;;
		esac
	done
}

profile_migrate() {
	local new="$1"
	local hash

	grep -qs /usr/lib/profile.d "$new" || return 0
	grep -qs /usr/lib/profile.d /etc/profile && return 0

	if [ -f /etc/profile ]; then
		hash="$(sed 's|^export PATH=.*|export PATH="%PATH%"|' /etc/profile | sha256sum)"

		# Start of the SHA-256 of every /etc/profile base-files has shipped
		# since 18.06.2. 64 bits are plenty to tell an edited file from these.
		case "${hash%% *}" in
		# 1bd6b91e0f9f ("base-files: provide more tolerant xterm detection")
		57d8cc95dad86bc0*) ;;
		# 12020f8a95d2 ("base-files: Add /etc/shinit for non-login shell init")
		e54cc63c8aad2a14*) ;;
		# 7994461a5a1c ("base-files: replace fgrep with grep -F")
		dbc7610b82221169*) ;;
		# c19c31f7aa6f ("base-files: add migration information for APK")
		be3494f6e207c57e*) ;;
		# 6f9384f4a495 ("base-files: fix manger->manager typo")
		efefdb102bde901f*) ;;
		# eb71d1000968 ("base-files: split /etc/profile")
		15b1b38c078682d8*) ;;
		# 9b7ffed9ebbc ("base-files: allow to skip unwanted scripts")
		5c0caa00f7c791af*) ;;
		*)
			mkdir -p /etc/profile.d
			mv -f /etc/profile /etc/profile.d/profile.legacy
			;;
		esac
	fi

	cp "$new" /etc/profile
}

# lexically, without looking at the file system or following links
path_normalize() {
	local IFS=/
	local part out= root= noglob=

	case "$1" in /*) root=/ ;; esac
	case "$-" in *f*) noglob=1 ;; esac
	set -f
	for part in $1; do
		case "$part" in
		""|.) ;;
		..)
			case "$out" in
			""|..|*/..) [ -n "$root" ] || out="${out:+$out/}.." ;;
			*/*) out="${out%/*}" ;;
			*) out= ;;
			esac
			;;
		*) out="${out:+$out/}$part" ;;
		esac
	done
	[ -n "$noglob" ] || set +f
	[ -n "$out" ] && echo "$root$out" || echo "${root:-.}"
}

[ -z "$IPKG_INSTROOT" ] && [ -f /lib/config/uci.sh ] && . /lib/config/uci.sh || true
