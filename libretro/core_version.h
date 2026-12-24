#ifndef PARALLEISH_CORE_VERSION_H
#define PARALLEISH_CORE_VERSION_H

/* The release this source is, or is becoming. This line is its only
 * definition: frontends show it with the commit after it, and
 * tools/release/package.py refuses a release whose tag is not "v" and this. */
#define PARALLEISH_VERSION "0.3.0"

/* Follows the version in every build but a release's, which the release
 * workflow makes with PARALLEISH_RELEASE=1 (Makefile). */
#ifdef PARALLEISH_RELEASE
#define PARALLEISH_VERSION_SUFFIX ""
#else
#define PARALLEISH_VERSION_SUFFIX "-dev"
#endif

#endif
