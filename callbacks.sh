#!/bin/bash
# Tells FPP this plugin is a C++ library (libfpp-PortReporter.so), not a set
# of script callbacks.

for var in "$@"
do
	case $var in
		-l|--list)
			echo "c++"
			exit 0
		;;
		--)
			break
		;;
		*)
			printf "Unknown option %s\n" "$var"
			exit 1
		;;
	esac
done
