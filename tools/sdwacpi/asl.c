/*-
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * Copyright (c) 2026 Joseph Maloney
 *
 * Redistribution and use in source and binary forms, with or without
 * modification, are permitted provided that the following conditions
 * are met:
 * 1. Redistributions of source code must retain the above copyright
 *    notice, this list of conditions and the following disclaimer.
 * 2. Redistributions in binary form must reproduce the above copyright
 *    notice, this list of conditions and the following disclaimer in the
 *    documentation and/or other materials provided with the distribution.
 *
 * THIS SOFTWARE IS PROVIDED BY THE AUTHOR AND CONTRIBUTORS ``AS IS'' AND
 * ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE
 * IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE
 * ARE DISCLAIMED.  IN NO EVENT SHALL THE AUTHOR OR CONTRIBUTORS BE LIABLE
 * FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR CONSEQUENTIAL
 * DAMAGES (INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS
 * OR SERVICES; LOSS OF USE, DATA, OR PROFITS; OR BUSINESS INTERRUPTION)
 * HOWEVER CAUSED AND ON ANY THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT
 * LIABILITY, OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY
 * OUT OF THE USE OF THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF
 * SUCH DAMAGE.
 *
 * ASL namespace reader and a tiny method evaluator; see asl.h.
 */

#include <ctype.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "asl.h"

enum ttype { T_ID, T_NUM, T_STR, T_PUNCT, T_EOF };

struct tok {
	enum ttype	 t;
	char		*s;	/* ID, STR, PUNCT */
	uint64_t	 v;	/* NUM */
};

struct asl {
	struct tok	*tok;
	int		 ntok, captok;
	struct anode	*root;
	asl_memread_t	 memread;
	void		*memctx;
};

/* ---------------------------------------------------------------- */
/* Allocation helpers: the tool is short-lived, nothing is freed.    */

static void *
xcalloc(size_t n, size_t sz)
{
	void *p;

	if ((p = calloc(n, sz)) == NULL) {
		fprintf(stderr, "sdwacpi: out of memory\n");
		exit(2);
	}
	return (p);
}

static char *
xstrndup(const char *s, size_t n)
{
	char *p;

	p = xcalloc(1, n + 1);
	memcpy(p, s, n);
	return (p);
}

static struct aobj *
mkint(uint64_t v)
{
	struct aobj *o;

	o = xcalloc(1, sizeof(*o));
	o->t = AO_INT;
	o->i = v;
	return (o);
}

static struct aobj *
mkobj(enum aobj_type t)
{
	struct aobj *o;

	o = xcalloc(1, sizeof(*o));
	o->t = t;
	return (o);
}

/* ---------------------------------------------------------------- */
/* Tokenizer                                                          */

static void
addtok(struct asl *a, enum ttype t, const char *s, size_t n, uint64_t v)
{
	struct tok *k;

	if (a->ntok == a->captok) {
		a->captok = a->captok ? a->captok * 2 : 65536;
		a->tok = realloc(a->tok, a->captok * sizeof(*a->tok));
		if (a->tok == NULL) {
			fprintf(stderr, "sdwacpi: out of memory\n");
			exit(2);
		}
	}
	k = &a->tok[a->ntok++];
	k->t = t;
	k->s = s != NULL ? xstrndup(s, n) : NULL;
	k->v = v;
}

static int
isidch(int c)
{
	return (isalnum(c) || c == '_' || c == '\\' || c == '^' || c == '.');
}

static void
tokenize(struct asl *a, const char *p, size_t len)
{
	static const char *two[] = { "==", "!=", "<=", ">=", "&&", "||",
	    "<<", ">>", "++", "--", "+=", "-=", "|=", "&=", "^=", NULL };
	const char *end, *q;
	int i;

	end = p + len;
	while (p < end) {
		if (isspace((unsigned char)*p)) {
			p++;
			continue;
		}
		if (p + 1 < end && p[0] == '/' && p[1] == '*') {
			q = p + 2;
			while (q + 1 < end && !(q[0] == '*' && q[1] == '/'))
				q++;
			p = q + 2;
			continue;
		}
		if (p + 1 < end && p[0] == '/' && p[1] == '/') {
			while (p < end && *p != '\n')
				p++;
			continue;
		}
		if (*p == '"') {
			q = ++p;
			while (q < end && *q != '"') {
				if (*q == '\\' && q + 1 < end)
					q++;
				q++;
			}
			addtok(a, T_STR, p, q - p, 0);
			p = q < end ? q + 1 : q;
			continue;
		}
		if (isdigit((unsigned char)*p)) {
			char *ep;
			uint64_t v;

			v = strtoull(p, &ep, 0);
			addtok(a, T_NUM, NULL, 0, v);
			p = ep;
			continue;
		}
		if (isidch((unsigned char)*p)) {
			q = p;
			while (q < end && isidch((unsigned char)*q))
				q++;
			addtok(a, T_ID, p, q - p, 0);
			p = q;
			continue;
		}
		for (i = 0; two[i] != NULL; i++)
			if (p + 1 < end && p[0] == two[i][0] &&
			    p[1] == two[i][1])
				break;
		if (two[i] != NULL) {
			addtok(a, T_PUNCT, p, 2, 0);
			p += 2;
		} else {
			addtok(a, T_PUNCT, p, 1, 0);
			p++;
		}
	}
	addtok(a, T_EOF, NULL, 0, 0);
}

static int
ispunct_tok(struct asl *a, int i, const char *s)
{
	return (i < a->ntok && a->tok[i].t == T_PUNCT &&
	    strcmp(a->tok[i].s, s) == 0);
}

static int
isid(struct asl *a, int i, const char *s)
{
	return (i < a->ntok && a->tok[i].t == T_ID &&
	    strcmp(a->tok[i].s, s) == 0);
}

/* Index just past the bracket that matches the one at i. */
static int
skip_balanced(struct asl *a, int i)
{
	const char *open, *close;
	int depth;

	if (a->tok[i].t != T_PUNCT)
		return (i + 1);
	open = a->tok[i].s;
	if (strcmp(open, "(") == 0)
		close = ")";
	else if (strcmp(open, "{") == 0)
		close = "}";
	else if (strcmp(open, "[") == 0)
		close = "]";
	else
		return (i + 1);
	depth = 0;
	for (; i < a->ntok && a->tok[i].t != T_EOF; i++) {
		if (ispunct_tok(a, i, open))
			depth++;
		else if (ispunct_tok(a, i, close) && --depth == 0)
			return (i + 1);
	}
	return (i);
}

/* ---------------------------------------------------------------- */
/* Namespace                                                          */

static void
nameseg(const char *s, size_t n, char out[5])
{
	size_t i;

	memset(out, '_', 4);
	out[4] = '\0';
	for (i = 0; i < n && i < 4; i++)
		out[i] = toupper((unsigned char)s[i]);
}

struct anode *
asl_child(struct anode *n, const char *name)
{
	struct anode *c;
	char seg[5];

	nameseg(name, strlen(name), seg);
	for (c = n->child; c != NULL; c = c->next)
		if (strcmp(c->name, seg) == 0)
			return (c);
	return (NULL);
}

static struct anode *
child_seg(struct anode *n, const char seg[5], int create)
{
	struct anode *c, **pp;

	for (c = n->child; c != NULL; c = c->next)
		if (strcmp(c->name, seg) == 0)
			return (c);
	if (!create)
		return (NULL);
	c = xcalloc(1, sizeof(*c));
	memcpy(c->name, seg, 5);
	c->kind = AN_SCOPE;
	c->parent = n;
	for (pp = &n->child; *pp != NULL; pp = &(*pp)->next)
		;
	*pp = c;
	return (c);
}

static struct anode *
resolve(struct asl *a, struct anode *scope, const char *path, int create)
{
	struct anode *n, *s;
	const char *p, *dot;
	char seg[5];
	int prefixed;

	n = scope;
	p = path;
	prefixed = 0;
	if (*p == '\\') {
		n = a->root;
		p++;
		prefixed = 1;
	}
	while (*p == '^') {
		if (n->parent != NULL)
			n = n->parent;
		p++;
		prefixed = 1;
	}
	if (*p == '\0')
		return (n);

	/* A single name segment searches the scope and its parents. */
	if (!prefixed && strchr(p, '.') == NULL && !create) {
		nameseg(p, strlen(p), seg);
		for (s = n; s != NULL; s = s->parent) {
			struct anode *c = child_seg(s, seg, 0);
			if (c != NULL)
				return (c);
		}
		return (NULL);
	}
	for (;;) {
		dot = strchr(p, '.');
		nameseg(p, dot != NULL ? (size_t)(dot - p) : strlen(p), seg);
		n = child_seg(n, seg, create != 0);
		if (n == NULL || dot == NULL)
			return (n);
		p = dot + 1;
	}
}

struct anode *
asl_lookup(struct asl *a, struct anode *scope, const char *path)
{
	struct anode *n, *s;

	if (scope == NULL)
		scope = a->root;
	n = resolve(a, scope, path, 0);
	if (n != NULL || path[0] == '\\' || path[0] == '^' ||
	    strchr(path, '.') == NULL)
		return (n);
	/* Relative multi-segment path: try from each ancestor. */
	for (s = scope->parent; s != NULL; s = s->parent)
		if ((n = resolve(a, s, path, 0)) != NULL)
			return (n);
	return (NULL);
}

struct anode *
asl_root(struct asl *a)
{
	return (a->root);
}

void
asl_path(struct anode *n, char *buf, size_t len)
{
	char tmp[512];

	if (n == NULL || n->parent == NULL) {
		snprintf(buf, len, "\\");
		return;
	}
	tmp[0] = '\0';
	for (; n->parent != NULL; n = n->parent) {
		char t2[512];

		snprintf(t2, sizeof(t2), "%s%s%s", n->name,
		    tmp[0] != '\0' ? "." : "", tmp);
		snprintf(tmp, sizeof(tmp), "%s", t2);
	}
	snprintf(buf, len, "\\%s", tmp);
}

void
asl_set_memread(struct asl *a, asl_memread_t fn, void *ctx)
{
	a->memread = fn;
	a->memctx = ctx;
}

static void
walk(struct anode *n, asl_walk_t fn, void *arg)
{
	struct anode *c;

	fn(n, arg);
	for (c = n->child; c != NULL; c = c->next)
		walk(c, fn, arg);
}

void
asl_walk(struct asl *a, asl_walk_t fn, void *arg)
{
	walk(a->root, fn, arg);
}

/* ---------------------------------------------------------------- */
/* Data objects                                                       */

static struct aobj *parse_data(struct asl *a, int *ip);

static int
const_int(struct asl *a, int i, uint64_t *v)
{
	if (a->tok[i].t == T_NUM) {
		*v = a->tok[i].v;
		return (1);
	}
	if (isid(a, i, "Zero")) {
		*v = 0;
		return (1);
	}
	if (isid(a, i, "One")) {
		*v = 1;
		return (1);
	}
	if (isid(a, i, "Ones")) {
		*v = ~(uint64_t)0;
		return (1);
	}
	return (0);
}

static struct aobj *
parse_package(struct asl *a, int *ip)
{
	struct aobj *o, *e;
	size_t cap;
	int i;

	uint64_t decl;

	decl = 0;
	i = *ip + 1;			/* past Package/VarPackage */
	if (ispunct_tok(a, i, "(")) {
		if (!const_int(a, i + 1, &decl) || !ispunct_tok(a, i + 2, ")"))
			decl = 0;
		i = skip_balanced(a, i);
	}
	o = mkobj(AO_PKG);
	cap = 0;
	if (!ispunct_tok(a, i, "{")) {
		*ip = i;
		return (o);
	}
	i++;
	while (!ispunct_tok(a, i, "}") && a->tok[i].t != T_EOF) {
		if (ispunct_tok(a, i, ",")) {
			i++;
			continue;
		}
		e = parse_data(a, &i);
		if (o->n == cap) {
			cap = cap ? cap * 2 : 8;
			o->el = realloc(o->el, cap * sizeof(*o->el));
		}
		o->el[o->n++] = e;
	}
	/* Declared elements without an initializer are uninitialized. */
	if (decl > o->n && decl <= 4096) {
		o->el = realloc(o->el, decl * sizeof(*o->el));
		while (o->n < decl)
			o->el[o->n++] = mkobj(AO_NONE);
	}
	*ip = i + 1;
	return (o);
}

static struct aobj *
parse_buffer(struct asl *a, int *ip)
{
	struct aobj *o;
	uint64_t v;
	size_t cap;
	int i;

	i = *ip + 1;
	o = mkobj(AO_BUF);
	if (ispunct_tok(a, i, "(")) {
		if (const_int(a, i + 1, &v) && ispunct_tok(a, i + 2, ")"))
			o->blen = (size_t)v;	/* declared size */
		i = skip_balanced(a, i);
	}
	if (!ispunct_tok(a, i, "{")) {
		o->buf = xcalloc(o->blen + 1, 1);
		*ip = i;
		return (o);
	}
	i++;
	cap = o->blen > 16 ? o->blen : 16;
	o->buf = xcalloc(cap, 1);
	o->blen = 0;
	while (!ispunct_tok(a, i, "}") && a->tok[i].t != T_EOF) {
		if (a->tok[i].t == T_STR) {
			size_t n = strlen(a->tok[i].s) + 1;

			if (o->blen + n > cap) {
				cap = (o->blen + n) * 2;
				o->buf = realloc(o->buf, cap);
			}
			memcpy(o->buf + o->blen, a->tok[i].s, n);
			o->blen += n;
		} else if (const_int(a, i, &v)) {
			if (o->blen == cap) {
				cap *= 2;
				o->buf = realloc(o->buf, cap);
			}
			o->buf[o->blen++] = (uint8_t)v;
		}
		i++;
	}
	*ip = i + 1;
	return (o);
}

static struct aobj *
parse_data(struct asl *a, int *ip)
{
	struct aobj *o;
	uint64_t v;
	int i;

	i = *ip;
	if (const_int(a, i, &v)) {
		*ip = i + 1;
		return (mkint(v));
	}
	if (a->tok[i].t == T_STR) {
		o = mkobj(AO_STR);
		o->s = xstrndup(a->tok[i].s, strlen(a->tok[i].s));
		*ip = i + 1;
		return (o);
	}
	if (a->tok[i].t == T_ID) {
		const char *s = a->tok[i].s;

		if (strcmp(s, "Package") == 0 || strcmp(s, "VarPackage") == 0)
			return (parse_package(a, ip));
		if (strcmp(s, "Buffer") == 0)
			return (parse_buffer(a, ip));
		if (strcmp(s, "ToUUID") == 0 && ispunct_tok(a, i + 1, "(") &&
		    a->tok[i + 2].t == T_STR) {
			char *p;

			o = mkobj(AO_UUID);
			o->s = xstrndup(a->tok[i + 2].s,
			    strlen(a->tok[i + 2].s));
			for (p = o->s; *p != '\0'; p++)
				*p = tolower((unsigned char)*p);
			*ip = skip_balanced(a, i + 1);
			return (o);
		}
		if (ispunct_tok(a, i + 1, "(")) {
			/* EisaId, Unicode, ResourceTemplate, ...: opaque. */
			o = mkobj(AO_NONE);
			o->s = xstrndup(s, strlen(s));
			i = skip_balanced(a, i + 1);
			if (ispunct_tok(a, i, "{"))
				i = skip_balanced(a, i);
			*ip = i;
			return (o);
		}
		o = mkobj(AO_REF);
		o->s = xstrndup(s, strlen(s));
		*ip = i + 1;
		return (o);
	}
	*ip = i + 1;
	return (mkobj(AO_NONE));
}

/* ---------------------------------------------------------------- */
/* Term list                                                          */

static void parse_terms(struct asl *a, int i, int end, struct anode *scope);

static int
body_after(struct asl *a, int i, int *bbeg, int *bend)
{
	/* i points at '(' of the header; returns index past the body. */
	i = skip_balanced(a, i);
	if (!ispunct_tok(a, i, "{")) {
		*bbeg = *bend = i;
		return (i);
	}
	*bbeg = i + 1;
	*bend = skip_balanced(a, i) - 1;
	return (*bend + 1);
}

static void
parse_field(struct asl *a, int i, int end, struct anode *scope,
    const char *region)
{
	struct anode *f;
	uint32_t bit;
	uint64_t v;

	bit = 0;
	while (i < end) {
		if (isid(a, i, "Offset") && ispunct_tok(a, i + 1, "(") &&
		    const_int(a, i + 2, &v)) {
			bit = (uint32_t)v * 8;
			i = skip_balanced(a, i + 1);
		} else if ((isid(a, i, "AccessAs") ||
		    isid(a, i, "Connection")) && ispunct_tok(a, i + 1, "(")) {
			i = skip_balanced(a, i + 1);
		} else if (ispunct_tok(a, i, ",")) {
			i++;
			if (i < end && const_int(a, i, &v)) {
				bit += (uint32_t)v;	/* reserved bits */
				i++;
			}
		} else if (a->tok[i].t == T_ID && ispunct_tok(a, i + 1, ",") &&
		    const_int(a, i + 2, &v)) {
			f = resolve(a, scope, a->tok[i].s, 1);
			f->kind = AN_FIELD;
			f->fregion = xstrndup(region, strlen(region));
			f->fscope = scope;
			f->fbit = bit;
			f->fwidth = (uint32_t)v;
			bit += (uint32_t)v;
			i += 3;
		} else
			i++;
	}
}

static void
parse_terms(struct asl *a, int i, int end, struct anode *scope)
{
	struct anode *n;
	const char *kw;
	int bb, be;
	uint64_t v;

	while (i < end && a->tok[i].t != T_EOF) {
		if (a->tok[i].t != T_ID) {
			i++;
			continue;
		}
		kw = a->tok[i].s;
		if (!ispunct_tok(a, i + 1, "(")) {
			/* Else { ... } at scope level */
			if (strcmp(kw, "Else") == 0 &&
			    ispunct_tok(a, i + 1, "{")) {
				be = skip_balanced(a, i + 1);
				parse_terms(a, i + 2, be - 1, scope);
				i = be;
				continue;
			}
			i++;
			continue;
		}
		if (strcmp(kw, "DefinitionBlock") == 0) {
			i = body_after(a, i + 1, &bb, &be);
			parse_terms(a, bb, be, a->root);
		} else if (strcmp(kw, "Scope") == 0 &&
		    a->tok[i + 2].t == T_ID) {
			/* Scope (NAME) follows the search rules first. */
			n = asl_lookup(a, scope, a->tok[i + 2].s);
			if (n == NULL)
				n = resolve(a, scope, a->tok[i + 2].s, 1);
			i = body_after(a, i + 1, &bb, &be);
			parse_terms(a, bb, be, n);
		} else if ((strcmp(kw, "Device") == 0 ||
		    strcmp(kw, "Processor") == 0 ||
		    strcmp(kw, "ThermalZone") == 0 ||
		    strcmp(kw, "PowerResource") == 0) &&
		    a->tok[i + 2].t == T_ID) {
			n = resolve(a, scope, a->tok[i + 2].s, 1);
			n->kind = strcmp(kw, "Device") == 0 ? AN_DEVICE :
			    AN_OTHER;
			i = body_after(a, i + 1, &bb, &be);
			parse_terms(a, bb, be, n);
		} else if (strcmp(kw, "Name") == 0 &&
		    a->tok[i + 2].t == T_ID && ispunct_tok(a, i + 3, ",")) {
			n = resolve(a, scope, a->tok[i + 2].s, 1);
			n->kind = AN_NAME;
			bb = i + 4;
			n->obj = parse_data(a, &bb);
			i = skip_balanced(a, i + 1);
		} else if (strcmp(kw, "Method") == 0 &&
		    a->tok[i + 2].t == T_ID) {
			n = resolve(a, scope, a->tok[i + 2].s, 1);
			n->kind = AN_METHOD;
			n->nargs = 0;
			if (ispunct_tok(a, i + 3, ",") &&
			    const_int(a, i + 4, &v))
				n->nargs = (int)v;
			i = body_after(a, i + 1, &bb, &be);
			n->mbeg = bb;
			n->mend = be;
		} else if (strcmp(kw, "OperationRegion") == 0 &&
		    a->tok[i + 2].t == T_ID) {
			n = resolve(a, scope, a->tok[i + 2].s, 1);
			n->kind = AN_REGION;
			bb = i + 4;
			n->space = isid(a, bb, "SystemMemory") ? 0 : -1;
			if (a->tok[bb].t == T_NUM)
				n->space = (int)a->tok[bb].v;
			bb += 2;
			n->raddr = parse_data(a, &bb);
			bb++;
			n->rlen = parse_data(a, &bb);
			i = skip_balanced(a, i + 1);
		} else if (strcmp(kw, "Field") == 0 &&
		    a->tok[i + 2].t == T_ID) {
			const char *region = a->tok[i + 2].s;

			i = body_after(a, i + 1, &bb, &be);
			parse_field(a, bb, be, scope, region);
		} else if (strcmp(kw, "If") == 0 ||
		    strcmp(kw, "ElseIf") == 0) {
			/* Conditional definitions: take both branches. */
			i = body_after(a, i + 1, &bb, &be);
			parse_terms(a, bb, be, scope);
		} else {
			/* External, IndexField, BankField, statements, ... */
			i = skip_balanced(a, i + 1);
			if (ispunct_tok(a, i, "{"))
				i = skip_balanced(a, i);
		}
	}
}

struct asl *
asl_parse(const char *text, size_t len)
{
	struct asl *a;

	a = xcalloc(1, sizeof(*a));
	a->root = xcalloc(1, sizeof(*a->root));
	strcpy(a->root->name, "\\");
	tokenize(a, text, len);
	parse_terms(a, 0, a->ntok, a->root);
	return (a);
}

/* ---------------------------------------------------------------- */
/* Evaluator                                                          */

#define	MAX_DEPTH	16
#define	MAX_STEPS	200000

struct frame {
	struct aobj	*args[7];
	struct aobj	*locals[8];
	struct anode	*scope;
	struct aobj	*ret;
	int		 returned;
};

struct ev {
	struct asl	*a;
	char		*err;
	size_t		 errlen;
	int		 failed;
	int		 depth;
	long		 steps;
};

/* An expression value: an object, or a reference to a storage place. */
enum vkind { V_OBJ, V_ELEM, V_LOCAL, V_ARG, V_NODE };

struct val {
	enum vkind	 k;
	struct aobj	*o;
	struct aobj	*pkg;
	size_t		 idx;
	int		 slot;
	struct anode	*node;
};

static void
fail(struct ev *e, const char *fmt, ...)
{
	va_list ap;

	if (e->failed)
		return;
	e->failed = 1;
	va_start(ap, fmt);
	vsnprintf(e->err, e->errlen, fmt, ap);
	va_end(ap);
}

static struct aobj *call_method(struct ev *, struct anode *,
    struct aobj **, int);
static struct val expr(struct ev *, struct frame *, int *, int);

static struct aobj *
field_read(struct ev *e, struct anode *f)
{
	struct anode *r;
	struct aobj *ab;
	uint8_t buf[16];
	uint64_t base, v;
	uint32_t first, nbytes, k;

	r = asl_lookup(e->a, f->fscope, f->fregion);
	if (r == NULL || r->kind != AN_REGION) {
		fail(e, "field %s: region %s not found", f->name, f->fregion);
		return (NULL);
	}
	if (r->space != 0) {
		fail(e, "field %s: region %s is not SystemMemory", f->name,
		    r->name);
		return (NULL);
	}
	ab = r->raddr;
	if (ab != NULL && ab->t == AO_REF) {
		struct anode *bn = asl_lookup(e->a, r->parent, ab->s);

		ab = bn != NULL && bn->kind == AN_NAME ? bn->obj : NULL;
	}
	if (ab == NULL || ab->t != AO_INT) {
		fail(e, "field %s: base of region %s unknown", f->name,
		    r->name);
		return (NULL);
	}
	base = ab->i;
	if (f->fwidth == 0 || f->fwidth > 64) {
		fail(e, "field %s: width %u unsupported", f->name, f->fwidth);
		return (NULL);
	}
	if (e->a->memread == NULL) {
		fail(e, "field %s: no memory source (offline, no NVS dump)",
		    f->name);
		return (NULL);
	}
	first = f->fbit / 8;
	nbytes = (f->fbit % 8 + f->fwidth + 7) / 8;
	if (e->a->memread(e->a->memctx, base + first, buf, nbytes) != 0) {
		fail(e, "field %s: cannot read memory at 0x%jx", f->name,
		    (uintmax_t)(base + first));
		return (NULL);
	}
	v = 0;
	for (k = 0; k < nbytes && k < 8; k++)
		v |= (uint64_t)buf[k] << (8 * k);
	if (nbytes > 8)		/* unaligned 64-bit field */
		v = (v >> (f->fbit % 8)) |
		    ((uint64_t)buf[8] << (64 - f->fbit % 8));
	else
		v >>= f->fbit % 8;
	if (f->fwidth < 64)
		v &= ((uint64_t)1 << f->fwidth) - 1;
	return (mkint(v));
}

static struct aobj *
deref(struct ev *e, struct frame *fr, struct val v)
{
	struct aobj *o;

	switch (v.k) {
	case V_OBJ:
		return (v.o);
	case V_ELEM:
		if (v.idx >= v.pkg->n) {
			fail(e, "index %zu out of range", v.idx);
			return (NULL);
		}
		return (v.pkg->el[v.idx]);
	case V_LOCAL:
		o = fr->locals[v.slot];
		return (o != NULL ? o : mkint(0));
	case V_ARG:
		o = fr->args[v.slot];
		return (o != NULL ? o : mkint(0));
	case V_NODE:
		o = asl_eval(e->a, v.node, e->err, e->errlen);
		if (o == NULL)
			e->failed = 1;	/* asl_eval filled e->err */
		return (o);
	}
	return (NULL);
}

static int
toint(struct ev *e, struct aobj *o, uint64_t *out)
{
	size_t k;

	if (o == NULL)
		return (0);
	switch (o->t) {
	case AO_INT:
		*out = o->i;
		return (1);
	case AO_BUF:
		*out = 0;
		for (k = 0; k < o->blen && k < 8; k++)
			*out |= (uint64_t)o->buf[k] << (8 * k);
		return (1);
	case AO_STR:
		*out = strtoull(o->s, NULL, 16);
		return (1);
	default:
		fail(e, "cannot convert object to integer");
		return (0);
	}
}

static struct val
objval(struct aobj *o)
{
	struct val v;

	memset(&v, 0, sizeof(v));
	v.k = V_OBJ;
	v.o = o;
	return (v);
}

static int
parse_args(struct ev *e, struct frame *fr, int *ip, struct aobj **args,
    int max)
{
	struct val v;
	int i, n;

	i = *ip;
	n = 0;
	if (!ispunct_tok(e->a, i, "(")) {
		fail(e, "expected '('");
		return (-1);
	}
	i++;
	while (!e->failed && !ispunct_tok(e->a, i, ")")) {
		if (ispunct_tok(e->a, i, ",")) {
			i++;
			continue;
		}
		v = expr(e, fr, &i, 0);
		if (n < max)
			args[n] = deref(e, fr, v);
		n++;
	}
	*ip = i + 1;
	return (n);
}

static struct val
primary(struct ev *e, struct frame *fr, int *ip)
{
	struct asl *a = e->a;
	struct aobj *args[7];
	struct anode *n;
	struct val v;
	const char *s;
	uint64_t x;
	int i, nargs;

	memset(&v, 0, sizeof(v));
	i = *ip;
	if (const_int(a, i, &x)) {
		*ip = i + 1;
		return (objval(mkint(x)));
	}
	if (a->tok[i].t == T_STR) {
		*ip = i;
		return (objval(parse_data(a, ip)));
	}
	if (ispunct_tok(a, i, "(")) {
		i++;
		v = expr(e, fr, &i, 0);
		if (!ispunct_tok(a, i, ")"))
			fail(e, "expected ')'");
		*ip = i + 1;
		return (v);
	}
	if (ispunct_tok(a, i, "!") || ispunct_tok(a, i, "~")) {
		int bang = ispunct_tok(a, i, "!");

		i++;
		v = primary(e, fr, &i);
		*ip = i;
		if (!toint(e, deref(e, fr, v), &x))
			return (objval(mkint(0)));
		return (objval(mkint(bang ? (x == 0) : ~x)));
	}
	if (a->tok[i].t != T_ID) {
		fail(e, "unexpected token");
		*ip = i + 1;
		return (objval(mkint(0)));
	}
	s = a->tok[i].s;
	if (strncmp(s, "Local", 5) == 0 && s[5] >= '0' && s[5] <= '7' &&
	    s[6] == '\0') {
		v.k = V_LOCAL;
		v.slot = s[5] - '0';
		*ip = i + 1;
		return (v);
	}
	if (strncmp(s, "Arg", 3) == 0 && s[3] >= '0' && s[3] <= '6' &&
	    s[4] == '\0') {
		v.k = V_ARG;
		v.slot = s[3] - '0';
		*ip = i + 1;
		return (v);
	}
	if (strcmp(s, "Package") == 0 || strcmp(s, "VarPackage") == 0 ||
	    strcmp(s, "Buffer") == 0 || strcmp(s, "ToUUID") == 0) {
		*ip = i;
		return (objval(parse_data(a, ip)));
	}
	if (strcmp(s, "DerefOf") == 0 || strcmp(s, "ToInteger") == 0 ||
	    strcmp(s, "SizeOf") == 0) {
		struct aobj *o;

		i++;
		if (!ispunct_tok(a, i, "(")) {
			fail(e, "%s: expected '('", s);
			return (objval(mkint(0)));
		}
		i++;
		v = expr(e, fr, &i, 0);
		*ip = i + 1;
		o = deref(e, fr, v);
		if (o != NULL && o->t == AO_REF) {
			n = asl_lookup(a, fr->scope, o->s);
			o = n != NULL ? asl_eval(a, n, e->err, e->errlen) :
			    NULL;
		}
		if (o == NULL) {
			fail(e, "%s of nothing", s);
			return (objval(mkint(0)));
		}
		if (strcmp(s, "ToInteger") == 0) {
			if (!toint(e, o, &x))
				x = 0;
			return (objval(mkint(x)));
		}
		if (strcmp(s, "SizeOf") == 0) {
			x = o->t == AO_PKG ? o->n : o->t == AO_BUF ? o->blen :
			    o->t == AO_STR ? strlen(o->s) : 0;
			return (objval(mkint(x)));
		}
		return (objval(o));
	}
	if (strcmp(s, "CondRefOf") == 0) {
		i++;
		if (!ispunct_tok(a, i, "(") || a->tok[i + 1].t != T_ID ||
		    !ispunct_tok(a, i + 2, ")")) {
			fail(e, "CondRefOf: unsupported form");
			return (objval(mkint(0)));
		}
		n = asl_lookup(a, fr->scope, a->tok[i + 1].s);
		*ip = i + 3;
		return (objval(mkint(n != NULL)));
	}

	n = asl_lookup(a, fr->scope, s);
	if (n == NULL) {
		fail(e, "unresolved name %s", s);
		*ip = i + 1;
		return (objval(mkint(0)));
	}
	i++;
	if (n->kind == AN_METHOD) {
		memset(args, 0, sizeof(args));
		nargs = 0;
		if (ispunct_tok(a, i, "("))
			nargs = parse_args(e, fr, &i, args, 7);
		*ip = i;
		if (e->failed)
			return (objval(mkint(0)));
		return (objval(call_method(e, n, args, nargs)));
	}
	*ip = i;
	if (ispunct_tok(a, i, "(")) {
		fail(e, "unsupported operator %s", s);
		return (objval(mkint(0)));
	}
	v.k = V_NODE;
	v.node = n;
	return (v);
}

static struct val
postfix(struct ev *e, struct frame *fr, int *ip)
{
	struct aobj *o;
	struct val v, ix;
	uint64_t x;
	int i;

	v = primary(e, fr, ip);
	i = *ip;
	while (!e->failed && ispunct_tok(e->a, i, "[")) {
		i++;
		ix = expr(e, fr, &i, 0);
		if (!ispunct_tok(e->a, i, "]")) {
			fail(e, "expected ']'");
			break;
		}
		i++;
		o = deref(e, fr, v);
		if (o != NULL && o->t == AO_REF) {
			struct anode *n = asl_lookup(e->a, fr->scope, o->s);

			o = n != NULL ? asl_eval(e->a, n, e->err, e->errlen) :
			    NULL;
		}
		if (o == NULL || o->t != AO_PKG) {
			fail(e, "index of a non-package");
			break;
		}
		if (!toint(e, deref(e, fr, ix), &x))
			break;
		memset(&v, 0, sizeof(v));
		v.k = V_ELEM;
		v.pkg = o;
		v.idx = (size_t)x;
	}
	*ip = i;
	return (v);
}

static int
binop_prec(struct asl *a, int i)
{
	static const struct { const char *op; int prec; } ops[] = {
		{ "||", 1 }, { "&&", 2 }, { "|", 3 }, { "^", 4 }, { "&", 5 },
		{ "==", 6 }, { "!=", 6 }, { "<", 7 }, { ">", 7 }, { "<=", 7 },
		{ ">=", 7 }, { "<<", 8 }, { ">>", 8 }, { "+", 9 }, { "-", 9 },
		{ "*", 10 }, { "/", 10 }, { "%", 10 }, { NULL, 0 }
	};
	int k;

	if (a->tok[i].t != T_PUNCT)
		return (0);
	for (k = 0; ops[k].op != NULL; k++)
		if (strcmp(a->tok[i].s, ops[k].op) == 0)
			return (ops[k].prec);
	return (0);
}

static struct val
expr(struct ev *e, struct frame *fr, int *ip, int minprec)
{
	struct val lhs, rhs;
	uint64_t x, y, r;
	const char *op;
	int prec;

	lhs = postfix(e, fr, ip);
	while (!e->failed && (prec = binop_prec(e->a, *ip)) > minprec) {
		op = e->a->tok[*ip].s;
		(*ip)++;
		rhs = expr(e, fr, ip, prec);
		if (!toint(e, deref(e, fr, lhs), &x) ||
		    !toint(e, deref(e, fr, rhs), &y))
			break;
		if (strcmp(op, "||") == 0) r = x || y;
		else if (strcmp(op, "&&") == 0) r = x && y;
		else if (strcmp(op, "|") == 0) r = x | y;
		else if (strcmp(op, "^") == 0) r = x ^ y;
		else if (strcmp(op, "&") == 0) r = x & y;
		else if (strcmp(op, "==") == 0) r = x == y;
		else if (strcmp(op, "!=") == 0) r = x != y;
		else if (strcmp(op, "<") == 0) r = x < y;
		else if (strcmp(op, ">") == 0) r = x > y;
		else if (strcmp(op, "<=") == 0) r = x <= y;
		else if (strcmp(op, ">=") == 0) r = x >= y;
		else if (strcmp(op, "<<") == 0) r = y < 64 ? x << y : 0;
		else if (strcmp(op, ">>") == 0) r = y < 64 ? x >> y : 0;
		else if (strcmp(op, "+") == 0) r = x + y;
		else if (strcmp(op, "-") == 0) r = x - y;
		else if (strcmp(op, "*") == 0) r = x * y;
		else if (strcmp(op, "/") == 0) r = y ? x / y : 0;
		else r = y ? x % y : 0;
		lhs = objval(mkint(r));
	}
	return (lhs);
}

static struct aobj *
copyval(struct aobj *o)
{
	/* Integers, strings and buffers are copied; packages are shared. */
	if (o != NULL && o->t == AO_INT)
		return (mkint(o->i));
	return (o);
}

static void
store(struct ev *e, struct frame *fr, struct val dst, struct aobj *o)
{
	o = copyval(o);
	switch (dst.k) {
	case V_ELEM:
		if (dst.idx >= dst.pkg->n)
			fail(e, "store: index %zu out of range", dst.idx);
		else
			dst.pkg->el[dst.idx] = o;
		break;
	case V_LOCAL:
		fr->locals[dst.slot] = o;
		break;
	case V_ARG:
		fr->args[dst.slot] = o;
		break;
	case V_NODE:
		if (dst.node->kind == AN_NAME)
			dst.node->obj = o;
		else
			/* Never write fields: they are real memory. */
			fail(e, "store to %s (%s) refused", dst.node->name,
			    dst.node->kind == AN_FIELD ? "field" : "object");
		break;
	default:
		fail(e, "store to a constant");
	}
}

static void exec_block(struct ev *, struct frame *, int, int);

static int
exec_stmt(struct ev *e, struct frame *fr, int i, int end)
{
	struct asl *a = e->a;
	struct aobj *o;
	struct val v, dst;
	uint64_t x;
	int bb, be, taken;

	if (++e->steps > MAX_STEPS) {
		fail(e, "step limit");
		return (end);
	}
	if (isid(a, i, "If")) {
		taken = 0;
		for (;;) {
			int is_else = isid(a, i, "Else");

			i++;
			x = 1;
			if (!is_else) {
				v = expr(e, fr, &i, 0);
				if (!toint(e, deref(e, fr, v), &x))
					return (end);
			}
			if (!ispunct_tok(a, i, "{")) {
				fail(e, "If: expected block");
				return (end);
			}
			bb = i + 1;
			be = skip_balanced(a, i) - 1;
			if (!taken && x != 0) {
				exec_block(e, fr, bb, be);
				taken = 1;
			}
			i = be + 1;
			if (is_else || !(isid(a, i, "ElseIf") ||
			    isid(a, i, "Else")))
				break;
		}
		return (i);
	}
	if (isid(a, i, "Return")) {
		i++;
		o = mkint(0);
		if (ispunct_tok(a, i, "(")) {
			i++;
			if (!ispunct_tok(a, i, ")"))
				o = deref(e, fr, expr(e, fr, &i, 0));
			i++;
		}
		fr->ret = o;
		fr->returned = 1;
		return (i);
	}
	if (isid(a, i, "Noop") || isid(a, i, "Break") ||
	    isid(a, i, "Continue")) {
		fail(e, "%s unsupported", a->tok[i].s);
		return (end);
	}
	if (isid(a, i, "Store") && ispunct_tok(a, i + 1, "(")) {
		i += 2;
		o = deref(e, fr, expr(e, fr, &i, 0));
		if (!ispunct_tok(a, i, ",")) {
			fail(e, "Store: expected ','");
			return (end);
		}
		i++;
		dst = postfix(e, fr, &i);
		store(e, fr, dst, o);
		return (i + 1);
	}
	if (a->tok[i].t == T_ID && (isid(a, i, "While") ||
	    isid(a, i, "Switch") || isid(a, i, "Notify") ||
	    isid(a, i, "Sleep") || isid(a, i, "Stall") ||
	    isid(a, i, "Acquire") || isid(a, i, "Release") ||
	    isid(a, i, "Signal") || isid(a, i, "Wait") ||
	    isid(a, i, "Fatal") || isid(a, i, "Load") ||
	    isid(a, i, "Debug") || isid(a, i, "CreateField") ||
	    isid(a, i, "CreateDWordField") || isid(a, i, "Name"))) {
		fail(e, "%s unsupported", a->tok[i].s);
		return (end);
	}

	/* Expression statement: assignment or method call. */
	v = postfix(e, fr, &i);
	if (e->failed)
		return (end);
	if (ispunct_tok(a, i, "=")) {
		i++;
		o = deref(e, fr, expr(e, fr, &i, 0));
		if (!e->failed)
			store(e, fr, v, o);
		return (i);
	}
	if (ispunct_tok(a, i, "|=") || ispunct_tok(a, i, "&=") ||
	    ispunct_tok(a, i, "+=") || ispunct_tok(a, i, "-=")) {
		uint64_t y;
		char op = a->tok[i].s[0];

		i++;
		o = deref(e, fr, expr(e, fr, &i, 0));
		if (!toint(e, deref(e, fr, v), &x) || !toint(e, o, &y))
			return (end);
		x = op == '|' ? (x | y) : op == '&' ? (x & y) :
		    op == '+' ? x + y : x - y;
		store(e, fr, v, mkint(x));
		return (i);
	}
	return (i);
}

static void
exec_block(struct ev *e, struct frame *fr, int i, int end)
{
	while (i < end && !e->failed && !fr->returned)
		i = exec_stmt(e, fr, i, end);
}

static struct aobj *
call_method(struct ev *e, struct anode *m, struct aobj **args, int nargs)
{
	struct frame fr;
	int k;

	if (e->depth >= MAX_DEPTH) {
		fail(e, "call depth limit at %s", m->name);
		return (NULL);
	}
	memset(&fr, 0, sizeof(fr));
	for (k = 0; k < nargs && k < 7; k++)
		fr.args[k] = args[k];
	fr.scope = m;		/* names resolve from the method's own node */
	e->depth++;
	exec_block(e, &fr, m->mbeg, m->mend);
	e->depth--;
	if (e->failed)
		return (NULL);
	return (fr.ret != NULL ? fr.ret : mkint(0));
}

struct aobj *
asl_eval(struct asl *a, struct anode *n, char *err, size_t errlen)
{
	struct ev e;
	struct aobj *o;

	memset(&e, 0, sizeof(e));
	e.a = a;
	e.err = err;
	e.errlen = errlen;
	switch (n->kind) {
	case AN_NAME:
		return (n->obj);
	case AN_FIELD:
		o = field_read(&e, n);
		return (e.failed ? NULL : o);
	case AN_METHOD:
		o = call_method(&e, n, NULL, 0);
		return (e.failed ? NULL : o);
	default:
		snprintf(err, errlen, "%s is not a data object", n->name);
		return (NULL);
	}
}
