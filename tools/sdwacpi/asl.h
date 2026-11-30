/*-
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * Copyright (c) 2026 Joseph Maloney
 *
 * A small reader for iasl-disassembled ASL: it builds the ACPI
 * namespace (scopes, devices, named data objects, methods, operation
 * regions and their fields) and can run simple control methods such as
 * the _INI that Intel reference firmware uses to patch the SoundWire
 * _DSD from NVS.  It is not a general AML interpreter: anything it
 * does not understand makes a method fail cleanly, and it never writes
 * to an operation region.
 */

#ifndef _ASL_H_
#define	_ASL_H_

#include <stddef.h>
#include <stdint.h>

enum aobj_type {
	AO_NONE, AO_INT, AO_STR, AO_BUF, AO_PKG, AO_UUID, AO_REF
};

struct aobj {
	enum aobj_type	  t;
	uint64_t	  i;
	char		 *s;		/* STR, UUID (lowercase), REF (path) */
	uint8_t		 *buf;
	size_t		  blen;
	struct aobj	**el;		/* PKG elements */
	size_t		  n;
};

enum anode_kind {
	AN_SCOPE, AN_DEVICE, AN_NAME, AN_METHOD, AN_REGION, AN_FIELD, AN_OTHER
};

struct anode {
	char		 name[5];
	enum anode_kind	 kind;
	struct anode	*parent, *child, *next;
	struct aobj	*obj;		/* AN_NAME */
	/* AN_METHOD: body tokens [mbeg, mend) and argument count. */
	int		 mbeg, mend, nargs;
	/* AN_REGION */
	int		 space;		/* 0 = SystemMemory */
	struct aobj	*raddr, *rlen;
	/* AN_FIELD */
	char		*fregion;
	struct anode	*fscope;
	uint32_t	 fbit, fwidth;
};

/* Physical memory reader for SystemMemory regions; returns 0 on success. */
typedef int (*asl_memread_t)(void *ctx, uint64_t addr, void *buf, size_t len);

struct asl;

struct asl	*asl_parse(const char *text, size_t len);
struct anode	*asl_root(struct asl *);
struct anode	*asl_lookup(struct asl *, struct anode *scope, const char *path);
struct anode	*asl_child(struct anode *, const char *name);
void		 asl_path(struct anode *, char *buf, size_t len);
void		 asl_set_memread(struct asl *, asl_memread_t, void *ctx);

/*
 * Evaluates a named object: a Name's value, a field read, or a method
 * call with no arguments.  Returns NULL and fills 'err' on failure.
 */
struct aobj	*asl_eval(struct asl *, struct anode *, char *err, size_t errlen);

/* Calls fn for every node of the namespace, depth first. */
typedef void (*asl_walk_t)(struct anode *, void *);
void		 asl_walk(struct asl *, asl_walk_t, void *);

#endif /* !_ASL_H_ */
