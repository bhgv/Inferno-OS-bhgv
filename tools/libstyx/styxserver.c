#include <lib9.h>
#include <styx.h>
#include "styxserver.h"
#include "styxaux.h"

#define MAXSTAT	(MSGMAX-9)
#define EMSGLEN			256		/* %r */

#define TABSZ	32	/* power of 2 */

static	unsigned long		boottime;
static	char*	eve = "inferno";
static	int		Debug = 0;

char Enomem[] =		"out of memory";
char Eperm[] =			"permission denied";
char Enodev[] =		"no free devices";
char Ehungup[] =		"write to hungup channel";
char	Eexist[] =			"file exists";
char Enonexist[] =		"file does not exist";
char Ebadcmd[] =		"bad command";
char Ebadarg[] =			"bad arg in system call";
char Enofid[] =			"no such fid";
char Enotdir[] =		"not a directory";
char	Eopen[] =			"already open";
char	Ebadfid[] =		"bad fid";

/* client state */
enum{
	CDISC = 01,
	CNREAD = 02,
	CRECV = 04,
};

typedef struct Walkqid Walkqid;

struct Fid
{
	Client 	*client;
	Fid *next;
	u32int	fid;
	ushort	open;
	ushort	mode;	/* read/write */
	vlong	offset;	/* in file */
	int		dri;		/* dirread index */
	Qid		qid;
	void	*aux;	/* owned until retirement */
	void	(*auxfree)(void*);	/* destructor picked when aux is attached */
};

struct Walkqid
{
	Fid	*clone;
	int	nqid;
	Qid	qid[1];
};

#define ASSERT(A,B) styxassert((A)!=0,B)

static int hash(Path);
static void deletefids(Client *);
static void cancelattach(Client *);
static void cancelreads(Client *, Fid *);
static int readtag(Client *, ushort);
static void flushread(Client *, ushort);

static void
styxfatal(char *fmt, ...)
{
	char buf[1024], *out;
	va_list arg;
	out = seprint(buf, buf+sizeof(buf), "Fatal error: ");
	va_start(arg, fmt);
	out = vseprint(out, buf+sizeof(buf), fmt, arg);
	va_end(arg);
	write(2, buf, out-buf);
	styxexit(1);
}

static void
styxassert(int vtrue, char *reason)
{
	if(!vtrue)
		styxfatal("assertion failed: %s\n", reason);
}

void *
styxmalloc(int bytes)
{
	char *m = malloc(bytes);
	if(m == nil)
		styxfatal(Enomem);
	memset(m, 0, bytes);
	return m;
}

void
styxfree(void *p)
{
	free(p);
}

void
styxdebug()
{
	Debug = 1;
}

#include "message-size.c"

static Client *
newclient(Styxserver *server, int fd)
{
	Client *c = (Client *)styxmalloc(sizeof(Client));

	if(Debug)
		fprint(2, "New client at %lux\n", (ulong)c);
	c->server = server;
	c->fd = fd;
	c->nread = 0;
	c->nc = 0;
	c->state = 0;
	c->msize = styxmessageceiling(server);
	c->versioned = -1;
	c->fids = nil;
	c->uname = strdup(eve);
	c->aname = strdup("");
	c->next = server->clients;
	server->clients = c;
	if(server->ops->newclient != nil && server->ops->newclient(c) != nil)
		c->state |= CDISC;
	return c;
}

static void
freeclient(Client *c)
{
	Client **p;
	Styxserver *server;

	if(Debug)
		fprint(2, "Freeing client at %lux\n", (ulong)c);
	server = c->server;
	cancelattach(c);
	cancelreads(c, nil);
	deletefids(c);
	if(server->ops->freeclient)
		server->ops->freeclient(c);
	for(p = &server->clients; *p; p = &(*p)->next)
		if(*p == c){
			styxclosesocket(c->fd);
			*p = c->next;
			free(c->uname);
			free(c->aname);
			free(c->large);
			if(server->curc == c)
				server->curc = nil;
			styxfree(c);
			return;
		}
}

static int
nbread(Client *c, int nr)
{
	int nb;

	if(c->state&CDISC)
		return -1;
	do
		nb = styxrecv(c->server, c->fd, styxmessageinput(c) + c->nread, nr, 0);
	while(nb < 0 && errno == EINTR);
	if(nb <= 0){
		c->nread = 0;
		c->state |= CDISC;
		return -1;
	}
	c->nread += nb;
	return 0;
}

/* Keep incomplete TCP frames until their remaining bytes arrive. */
static int
rd(Client *c, Fcall *r)
{
	u32int n;
	char *msg = styxmessageinput(c);
	uint capacity = styxmessagecapacity(c);

	if(c->nc > 0){
		if(c->nc > c->nread)
			goto Bad;
		c->nread -= c->nc;
		memmove(msg, msg+c->nc, c->nread);
		c->nc = 0;
	}
	if(c->state&CRECV){
		c->state &= ~CRECV;
		if(nbread(c, capacity-c->nread) != 0)
			goto Bad;
	}
	c->state &= ~CNREAD;
	if(c->nread < BIT32SZ)
		return 0;
	n = GBIT32((uchar*)msg);
	if(n < 7 || n > capacity || n > styxmessageceiling(c->server))
		goto Bad;
	if(c->nread >= 5 && msg[4] != Tversion && c->msize != 0 && n > c->msize)
		goto Bad;
	if(c->nread < n)
		return 0;
	c->nc = convM2S((uchar*)msg, n, r);
	if(c->nc != n)
		goto Bad;
	if(c->nread > n)
		c->state |= CNREAD;
	return 1;
Bad:
	c->state |= CDISC|CNREAD;
	r->ename = "invalid or closed Styx stream";
	return -1;
}

/* Complete one encoded reply; never discard a short transport write. */
static int
wr(Client *c, Fcall *r)
{
	int n, sent, m;
	char small[MSGMAX];
	char *buf = c->large ? c->large + 2U * c->largecap : small;
	uint capacity = styxmessagecapacity(c);

	n = convS2M(r, (uchar*)buf, capacity);
	if(n > (c->msize != 0 ? c->msize : MSGMAX)){
		r->type = Rerror;
		r->ename = "reply exceeds negotiated msize";
		n = convS2M(r, (uchar*)buf, capacity);
	}
	if(n <= 0)
		goto Bad;
	for(sent = 0; sent < n; sent += m){
		m = styxsend(c->server, c->fd, buf+sent, n-sent, 0);
		if(m < 0 && errno == EINTR){
			m = 0;
			continue;
		}
		if(m <= 0 || m > n-sent)
			goto Bad;
	}
	return sent;
Bad:
	c->state |= CDISC|CNREAD;
	return -1;
}

static void
sremove(Styxserver *server, Styxfile *f)
{
	Styxfile *s, *next, **p;

	if(f == nil)
		return;
	if(Debug)
		fprint(2, "Remove file %s Qid=%llx\n", f->d.name, f->d.qid.path);
	if(f->d.qid.type&QTDIR)
		for(s = f->child; s != nil; s = next){
			next = s->sibling;
			sremove(server, s);
	}
	for(p = &server->ftab[hash(f->d.qid.path)]; *p; p = &(*p)->next)
		if(*p == f){
			*p = f->next;
			break;
		}
	if(f->parent != nil)
		for(p = &f->parent->child; *p; p = &(*p)->sibling)
			if(*p == f){
				*p = f->sibling;
				break;
			}
	styxfree(f->d.name);
	styxfree(f->d.uid);
	styxfree(f->d.gid);
	styxfree(f);
}

int
styxrmfile(Styxserver *server, Path qid)
{
	Styxfile *f;

	f = styxfindfile(server, qid);
	if(f != nil){
		if(f->parent == nil)
			return -1;
		sremove(server, f);
		return 0;
	}
	return -1;
}

static void
incref(Styxfile *f)
{
	if(f != nil)
		f->ref++;
}

static void
decref(Styxfile *f)
{
	if(f != nil)
		--f->ref;
}

static void
increff(Fid *f)
{
	incref(styxfindfile(f->client->server, f->qid.path));
}

static void
decreff(Fid *f)
{
	decref(styxfindfile(f->client->server, f->qid.path));
}

static void
incopen(Fid *f)
{
	Styxfile *file;

	if(f->open && (file = styxfindfile(f->client->server, f->qid.path)) != nil)
		file->open++;
}

static void
decopen(Fid *f)
{
	Styxfile *file;

	if(f->open && (file = styxfindfile(f->client->server, f->qid.path)) != nil)
		file->open--;
}

int
styxperm(Styxfile *f, char *uid, int mode)
{
	int m, p;

	p = 0;
	switch(mode&3){
	case OREAD:	p = AREAD;	break;
	case OWRITE:	p = AWRITE;	break;
	case ORDWR:	p = AREAD+AWRITE;	break;
	case OEXEC:	p = AEXEC;	break;
	}
	if(mode&OTRUNC)
		p |= AWRITE;
	m = f->d.mode&7;
	if((p&m) == p)
		return 1;
	if(strcmp(f->d.uid, uid) == 0){
		m |= (f->d.mode>>6)&7;
		if((p&m) == p)
			return 1;
	}
	if(strcmp(f->d.gid, uid) == 0){
		m |= (f->d.mode>>3)&7;
		if((p&m) == p)
			return 1;
	}
	return 0;
}

static int
hash(Path path)
{
	return path&(TABSZ-1);
}

Styxfile *
styxfindfile(Styxserver *server, Path path)
{
	Styxfile *f;

	for(f = server->ftab[hash(path)]; f != nil; f = f->next){
		if(f->d.qid.path == path)
			return f;
	}
	return nil;
}

static Fid *
findfid(Client *c, u32int fid)
{
	Fid *f;
	for(f = c->fids; f && f->fid != fid; f = f->next)
		;
	return f;
}

static void
deletefid(Client *c, Fid *d)
{
	Fid **f;

	cancelreads(c, d);

	for(f = &c->fids; *f; f = &(*f)->next)
		if(*f == d){
			decreff(d);
			decopen(d);
			*f = d->next;
			if(c->current == d)
				c->current = nil;
			if(d->aux != nil && d->auxfree != nil)
				d->auxfree(d->aux);
			styxfree(d);
			return;
		}
}

/* Clunk session handles while the per-client backend context is still alive. */
static void
deletefids(Client *c)
{
	Fid *f, *g;
	Client *previous;

	previous = c->server->curc;
	c->server->curc = c;
	f = c->fids;
	c->fids = nil;
	c->current = nil;
	for(; f != nil; f = g){
		g = f->next;
		decreff(f);
		decopen(f);
		if(f->open && c->server->ops->close != nil)
			c->server->ops->close(f->qid, f->mode);
		if(f->aux != nil && f->auxfree != nil)
			f->auxfree(f->aux);
		styxfree(f);
	}
	c->server->curc = previous;
}

Fid *
newfid(Client *c, u32int fid, Qid qid){
	Fid *f;

	f = styxmalloc(sizeof(Fid));
	ASSERT(f, "newfid");
	f->client = c;
	f->fid = fid;
	f->open = 0;
	f->dri = 0;
	f->qid = qid;
	f->next = c->fids;
	c->fids = f;
	increff(f);
	return f;
}


int
eqqid(Qid a, Qid b)
{
	return a.path == b.path && a.vers == b.vers;
}

static Fid *
fidclone(Fid *old, u32int fid)
{
	Fid *new;

	new = newfid(old->client, fid, old->qid);
	return new;
}

static Walkqid*
devwalk(Client *c, Styxfile *file, Fid *fp, Fid *nfp, char **name, int nname, char **err)
{
	Styxserver *server;
	long j;
	Walkqid *wq;
	char *n;
	Styxfile *p, *f;
	Styxops *ops;
	Qid qid;

	*err = nil;
	server = c->server;
	ops = server->ops;

	wq = styxmalloc(sizeof(Walkqid)+(nname-1)*sizeof(Qid));
	wq->nqid = 0;

	p = file;
	qid = p != nil ? p->d.qid : fp->qid;
	for(j = 0; j < nname; j++){
		if(!(qid.type&QTDIR)){
			*err = Enotdir;
			goto Done;
		}
		if(p != nil && !styxperm(p, c->uname, OEXEC)){
			*err = Eperm;
			goto Done;
		}
		n = name[j];
		if(strcmp(n, ".") == 0){
    Accept:
			wq->qid[wq->nqid++] = nfp->qid;
			continue;
		}
		if(p != nil && strcmp(n, "..") == 0 && p->parent){
			decref(p);
			nfp->qid.path = p->parent->d.qid.path;
			nfp->qid.type = p->parent->d.qid.type;
			nfp->qid.vers = 0;
			incref(p->parent);
			p = p->parent;
			qid = p->d.qid;
			goto Accept;
		}
		
		if(ops->walk != nil){
			char *e;

			e = ops->walk(&qid, n);
			if(e == nil){
				decreff(nfp);
				nfp->qid = qid;
				increff(nfp);
				p = styxfindfile(server, qid.path);
				if(server->needfile && p == nil)
					goto Done;
				qid = p != nil ? p->d.qid : nfp->qid;
				goto Accept;
			}
			if(!server->needfile){
				*err = e;
				goto Done;
			}
		}

		if(p != nil)
		for(f = p->child; f != nil; f = f->sibling){
			if(strcmp(n, f->d.name) == 0){
				decref(p);
				nfp->qid.path = f->d.qid.path;
				nfp->qid.type = f->d.qid.type;
				nfp->qid.vers = 0;
				incref(f);
				p = f;
				qid = p->d.qid;
				goto Accept;
			}
		}
		if(j == 0 && *err == nil)
			*err = Enonexist;
		goto Done;
	}
Done:
	if(*err != nil){
		styxfree(wq);
		return nil;
	}
	return wq;
}

/* Emit whole live directory records; an undersized buffer must not look like EOF. */
static long
devdirread(Fid *fp, Styxfile *file, char *d, long n)
{
	long dsz, m;
	Styxfile *f;
	int i;

	f = file->child;
	for(i = 0; i < fp->dri && f != nil; i++)
		f = f->sibling;
	for(m = 0; m < n && f != nil; fp->dri++){
		dsz = sizeD2M(&f->d);
		if(dsz > n-m)
			return m != 0 ? m : -1;
		if(convD2M(&f->d, (uchar*)d, n-m) != dsz)
			return -1;
		m += dsz;
		d += dsz;
		f = f->sibling;
	}
	return m;
}

/* Provider directory data must contain only complete stat records. */
static int
validdir(char *data, ulong n)
{
	uint size;
	uchar *p;

	p = (uchar*)data;
	while(n != 0){
		if(n < BIT16SZ)
			return 0;
		size = GBIT16(p)+BIT16SZ;
		if(size > n || statcheck(p, size) < 0)
			return 0;
		p += size;
		n -= size;
	}
	return 1;
}

static char*
nilconv(char *s)
{
	if(s != nil && s[0] == '\0')
		return nil;
	return s;
}

static Styxfile *
newfile(Styxserver *server, Styxfile *parent, int isdir, Path qid, char *name, int mode, char *owner)
{
	Styxfile *file;
	Dir d;
	int h;

	if(qid == -1)
		qid = server->qidgen++;
	file = styxfindfile(server, qid);
	if(file != nil)
		return nil;
	if(parent != nil){
		for(file = parent->child; file != nil; file = file->sibling)
			if(strcmp(name, file->d.name) == 0)
				return nil;
	}
	file = (Styxfile *)styxmalloc(sizeof(Styxfile));
	file->parent = parent;
	file->child = nil;
	h = hash(qid);
	file->next = server->ftab[h];
	server->ftab[h] = file;
	if(parent){
		file->sibling = parent->child;
		parent->child = file;
	}else
		file->sibling = nil;

	d.type = 'X';
	d.dev = 'x';
	d.qid.path = qid;
	d.qid.type = 0;
	d.qid.vers = 0;
	d.mode = mode;
	d.atime = time(0);
	d.mtime = boottime;
	d.length = 0;
	d.name = strdup(name);
	d.uid = strdup(owner);
	d.gid = strdup(eve);
	d.muid = "";

	if(isdir){
		d.qid.type |= QTDIR;
		d.mode |= DMDIR;
	}
	else{
		d.qid.type &= ~QTDIR;
		d.mode &= ~DMDIR;
	}

	file->d = d;
	file->ref = 0;
	file->open = 0;
	if(Debug)
		fprint(2, "New file %s Qid=%llx\n", name, qid);
	return file;
}

#include "attach.c"
#include "read.c"

static void
dispatch(Client *c)
{
	Fcall f;
	Fid *fp, *nfp;
	int i, open, mode, isdir;
	long dircount;
	ulong count;
	uint statcap, messagesize;
	int versioned;
	char ebuf[EMSGLEN];
	Walkqid *wq;
	Styxfile *file;
	Dir dir;
	Qid qid;
	Styxops *ops;
	char strs[MSGMAX+4];

	ebuf[0] = 0;
	if(rd(c, &f) <= 0)
		return;
	if(f.type != Tversion && c->versioned < 0){
		f.type = Rerror;
		f.ename = "version not negotiated";
		wr(c, &f);
		return;
	}
	if(f.type != Tversion && ((c->attach != nil && c->attach->tag == f.tag) || readtag(c, f.tag))){
		c->state |= CDISC;
		return;
	}
	if(f.type == Tflush){
		if(c->attach != nil && c->attach->tag == f.oldtag)
			cancelattach(c);
		flushread(c, f.oldtag);
		f.type = Rflush;
		wr(c, &f);
		return;
	}
	ops = c->server->ops;
	file = nil;
	fp = findfid(c, f.fid);
	c->current = fp;
	if(f.type != Tversion && f.type != Tauth && f.type != Tattach){
		if(fp == nil){
			f.type = Rerror;
			f.ename = Enofid;
			wr(c, &f);
			return;
		}
		else{
			file = styxfindfile(c->server, fp->qid.path);
			if(c->server->needfile && file == nil){
				f.type = Rerror;
				f.ename = Enonexist;
				wr(c, &f);
				return;
			}
		}
	}
	/* if(fp == nil) fprint(2, "fid not found for %d\n", f.fid); */
	switch(f.type){
	case	Twalk:
		if(Debug){
			fprint(2, "Twalk %d %d", f.fid, f.newfid);
			for(i = 0; i < f.nwname; i++)
				fprint(2, " %s", f.wname[i]);
			fprint(2, "\n");
		}
		if(c->attach != nil && c->attach->fid == f.newfid){
			f.type = Rerror;
			f.ename = "fid reserved by pending attach";
			wr(c, &f);
			break;
		}
		nfp = findfid(c, f.newfid);
		f.type = Rerror;
		if(nfp != nil && f.newfid != f.fid){
			f.ename = "fid in use";
			if(Debug) fprint(2, "walk: %s\n", f.ename);
			wr(c, &f);
			break;
		}else if(fp->open){
			f.ename = "can't clone";
			wr(c, &f);
			break;
		}
		if(f.newfid != f.fid)
			nfp = fidclone(fp, f.newfid);
		else
			nfp = fp;
		if((wq = devwalk(c, file, fp, nfp, f.wname, f.nwname, &f.ename)) == nil){
			if(nfp != fp)
				deletefid(c, nfp);
			f.type = Rerror;
		}else{
			if(nfp != fp){
				if(wq->nqid != f.nwname)
					deletefid(c, nfp);
			}
			f.type = Rwalk;
			f.nwqid = wq->nqid;
			for(i = 0; i < wq->nqid; i++)
				f.wqid[i] = wq->qid[i];
			styxfree(wq);
		}
		wr(c, &f);
		break;
	case	Topen:
		if(Debug)
			fprint(2, "Topen %d\n", f.fid);
		f.ename = nil;
		if(fp->open)
			f.ename = Eopen;
		else if((fp->qid.type&QTDIR) && (f.mode&(OWRITE|OTRUNC|ORCLOSE)))
			f.ename = Eperm;
		else if(file != nil && !styxperm(file, c->uname, f.mode))
			f.ename = Eperm;
		else if((f.mode&ORCLOSE) && file != nil && file->parent != nil && !styxperm(file->parent, c->uname, OWRITE))
			f.ename = Eperm;
		if(f.ename != nil){
			f.type = Rerror;
			wr(c, &f);
			break;
		}
		f.ename = Enonexist;
		decreff(fp);
		if(ops->open == nil || (f.ename = ops->open(&fp->qid, f.mode)) == nil){
			f.type = Ropen;
			f.qid = fp->qid;
			fp->mode = f.mode;
			fp->open = 1;
			fp->offset = 0;
			incopen(fp);
		}
		else
			f.type = Rerror;
		increff(fp);
		wr(c, &f);
		break;
	case	Tcreate:
		if(Debug)
			fprint(2, "Tcreate %d %s\n", f.fid, f.name);
		f.ename = nil;
		if(fp->open)
			f.ename = Eopen;
		else if(!(fp->qid.type&QTDIR))
			f.ename = Enotdir;
		else if((f.perm&DMDIR) && (f.mode&(OWRITE|OTRUNC|ORCLOSE)))
			f.ename = Eperm;
		else if(file != nil && !styxperm(file, c->uname, OWRITE))
			f.ename = Eperm;
		if(f.ename != nil){
			f.type = Rerror;
			wr(c, &f);
			break;
		}
		f.ename = Eperm;
		decreff(fp);
		if(file != nil){
			if(f.perm&DMDIR)
				f.perm = (f.perm&~0777) | (file->d.mode&f.perm&0777) | DMDIR;
			else
				f.perm = (f.perm&(~0777|0111)) | (file->d.mode&f.perm&0666);
		}
		if(ops->create && (f.ename = ops->create(&fp->qid, f.name, f.perm, f.mode)) == nil){
			f.type = Rcreate;
			f.qid = fp->qid;
			fp->mode = f.mode;
			fp->open = 1;
			fp->offset = 0;
			incopen(fp);
		}
		else
			f.type = Rerror;
		increff(fp);
		wr(c, &f);
		break;
	case	Tread:
		if(Debug)
			fprint(2, "Tread %d\n", f.fid);
		if(!fp->open || (fp->mode&3) == OWRITE){
			f.type = Rerror;
			f.ename = Ebadfid;
			wr(c, &f);
			break;
		}
		if(f.count > styxmessagecapacity(c)-IOHDRSZ)
			f.count = styxmessagecapacity(c)-IOHDRSZ;
		if(c->msize != 0 && f.count > c->msize-IOHDRSZ)
			f.count = c->msize-IOHDRSZ;
		count = f.count;
		isdir = (fp->qid.type&QTDIR) || (file != nil && (file->d.qid.type&QTDIR));
		f.type = Rerror;
		f.ename = Eperm;
		if(isdir && file != nil && (c->server->needfile || ops->read == nil)){
			if(f.offset == 0){
				fp->dri = 0;
				fp->offset = 0;
			}
			if(f.offset != fp->offset)
				f.ename = "invalid directory offset";
			else{
				dircount = devdirread(fp, file, styxmessagedata(c), f.count);
				if(dircount < 0)
					f.ename = "directory entry exceeds read capacity";
				else{
					count = dircount;
					fp->offset += count;
					f.type = Rread;
				}
			}
		}else if(ops->read != nil){
			if(callbackdata(c, fp, &f, &count, isdir, Tread))
				break;
			if(f.ename == nil)
				f.type = Rread;
		}
		if(f.type == Rread){
			if(count > f.count){
				f.type = Rerror;
				f.ename = "invalid read count";
			}else if(isdir && !validdir(styxmessagedata(c), count)){
				f.type = Rerror;
				f.ename = "invalid directory records";
			}else{
				f.count = count;
				f.data = styxmessagedata(c);
			}
		}
		wr(c, &f);
		break;
	case	Twrite:
		if(Debug)
			fprint(2, "Twrite %d\n", f.fid);
		if(!fp->open || ((fp->mode&3) != OWRITE && (fp->mode&3) != ORDWR)){
			f.type = Rerror;
			f.ename = Ebadfid;
			wr(c, &f);
			break;
		}
		f.ename = Eperm;
		f.type = Rerror;
		count = f.count;
		isdir = (fp->qid.type&QTDIR) || (file != nil && (file->d.qid.type&QTDIR));
		if(ops->write && callbackdata(c, fp, &f, &count, isdir, Twrite)){
			break;
		}
		if(f.ename == nil){
			if(count > f.count)
				f.ename = "invalid write count";
			else{
				f.count = count;
				f.type = Rwrite;
			}
		}
		wr(c, &f);
		break;
	case	Tclunk:
		if(Debug)
			fprint(2, "Tclunk %d\n", f.fid);
		open = fp->open;
		mode = fp->mode;
		qid = fp->qid;
		deletefid(c, fp);
		f.type = Rclunk;
		if(open && ops->close && (f.ename = ops->close(qid, mode)) != nil)
			f.type = Rerror;
		wr(c, &f);
		break;
	case	Tremove:
		if(Debug)
			fprint(2, "Tremove %d\n", f.fid);
		if(file != nil && file->parent != nil && !styxperm(file->parent, c->uname, OWRITE)){
			f.type = Rerror;
			f.ename = Eperm;
			deletefid(c, fp);
			wr(c, &f);
			break;
		}
		f.ename = Eperm;
		if(ops->remove && (f.ename = ops->remove(fp->qid)) == nil) 
			f.type = Rremove;
		else
			f.type = Rerror;
		deletefid(c, fp);
		wr(c, &f);
		break;
	case	Tstat:
		if(Debug)
			fprint(2, "Tstat %d qid=%llx\n", f.fid, fp->qid.path);
		memset(&dir, 0, sizeof(dir));
		statcap = c->msize != 0 && c->msize-9 < MAXSTAT ? c->msize-9 : MAXSTAT;
		f.stat = styxmalloc(statcap);
		f.ename = "stat error";
		if(ops->stat == nil && file != nil){
			f.type = Rstat;
			f.nstat = convD2M(&file->d, f.stat, statcap);
		}
		else if(ops->stat && (f.ename = ops->stat(fp->qid, &dir)) == nil){
			f.type = Rstat;
			f.nstat = convD2M(&dir, f.stat, statcap);
		}
		else
			f.type = Rerror;
		if(f.type == Rstat && f.nstat <= BIT16SZ){
			f.type = Rerror;
			f.ename = "stat record exceeds message capacity";
		}
		wr(c, &f);
		styxfree(f.stat);
		break;
	case	Twstat:
		if(Debug)
			fprint(2, "Twstat %d\n", f.fid);
		f.ename = Eperm;
		memset(&dir, 0, sizeof(dir));
		if(f.nstat < STATFIXLEN || f.nstat > MAXSTAT || convM2D(f.stat, f.nstat, &dir, strs) != f.nstat){
			f.type = Rerror;
			f.ename = "invalid stat record";
			wr(c, &f);
			break;
		}
		dir.name = nilconv(dir.name);
		dir.uid = nilconv(dir.uid);
		dir.gid = nilconv(dir.gid);
		dir.muid = nilconv(dir.muid);
		if(ops->wstat && (f.ename = ops->wstat(fp->qid, &dir)) == nil)
			f.type = Rwstat;
		else
			f.type = Rerror;
		wr(c, &f);
		break;
	case	Tversion:
		if(f.tag != NOTAG || f.msize < STYX_MIN_MSIZE){
			f.type = Rerror;
			snprint(ebuf, sizeof(ebuf), "invalid version tag or msize below %ud", STYX_MIN_MSIZE);
			f.ename = ebuf;
			wr(c, &f);
			break;
		}
		messagesize = styxmessageceiling(c->server);
		if(f.msize < messagesize)
			messagesize = f.msize;
		versioned = strcmp(f.version, VERSION9P) == 0 ||
			strncmp(f.version, VERSION9P".", 7) == 0 ? 1 : -1;
		if(versioned > 0 && !styxmessagegrow(c, messagesize)){
			f.type = Rerror;
			f.ename = Enomem;
			wr(c, &f);
			break;
		}
		cancelattach(c);
		cancelreads(c, nil);
		deletefids(c);
		c->msize = messagesize;
		c->versioned = versioned;
		f.msize = c->msize;
		f.version = c->versioned > 0 ? VERSION9P : "unknown";
		f.type = Rversion;
		wr(c, &f);
		break;
	case Tauth:
		f.type = Rerror;
		f.ename = "authentication not provided";
		wr(c, &f);
		break;
	case Tattach:
		beginattach(c, &f);
		break;
	}
}

/* Current fid storage is borrowed only while a callback is executing. */
static void
run(Client *c)
{
	c->current = nil;
	dispatch(c);
	c->current = nil;
}

/* No implicit sharing or replacement of a native handle is allowed. */
int
styxsetauxowned(Styxserver *server, void *aux, void (*release)(void*))
{
	Fid *f;
	if(server == nil || server->curc == nil || release == nil || aux == nil)
		return -1;
	f = server->curc->current;
	if(f == nil || f->aux != nil)
		return -1;
	f->aux = aux;
	f->auxfree = release;
	return 0;
}

/* Preserve the server-wide destructor for callers with homogeneous contexts. */
int
styxsetaux(Styxserver *server, void *aux)
{
	return server == nil || server->ops == nil ? -1 : styxsetauxowned(server, aux, server->ops->freefid);
}

/* Return a borrowed native context, never a VM or wire pointer. */
/* EN/RU: See styxserver.h. / См. styxserver.h. */
int
styxcurrentfid(Styxserver *server, u32int *number)
{
    Client *client = server ? server->curc : nil;
    if (!client || !client->current || !number)
    {
        return 0;
    }
    *number = client->current->fid;
    return 1;
}

void*
styxgetaux(Styxserver *server)
{
	if(server == nil || server->curc == nil || server->curc->current == nil)
		return nil;
	return server->curc->current->aux;
}

char *
styxinit(Styxserver *server, Styxops *ops, char *port, int perm, int needfile)
{
	int i;

	if(Debug)
		fprint(2, "Initialising Styx server on port %s\n", port);
	if(perm == -1)
		perm = 0555;
	server->ops = ops;
	server->connfd = -1;
	server->maxmsize = 0;
	server->priv = nil;
	server->curc = nil;
	server->clients = nil;
	server->root = nil;
	server->ftab = (Styxfile**)malloc(TABSZ*sizeof(Styxfile*));
	if(server->ftab == nil)
		return Enomem;
	for(i = 0; i < TABSZ; i++)
		server->ftab[i] = nil;
	server->qidgen = Qroot+1;
	if(styxinitsocket() < 0){
		free(server->ftab);
		server->ftab = nil;
		return "styxinitsocket failed";
	}
	server->connfd = styxannounce(server, port);
	if(server->connfd < 0){
		styxend(server);
		return "can't announce on network port";
	}
	styxinitwait(server);
	server->root = newfile(server, nil, 1, Qroot, "/", perm|DMDIR, eve);
	server->needfile = needfile;
	return nil;
}

/* Release common state after the owning platform admits synchronous teardown. */
void
styxendserver(Styxserver *server)
{
	Client *c;

	while((c = server->clients) != nil){
		server->curc = c;
		if(server->priv != nil)
			styxfreeclient(server, c->fd);
		freeclient(c);
	}
	server->curc = nil;
	if(server->root != nil)
		sremove(server, server->root);
	server->root = nil;
	free(server->ftab);
	server->ftab = nil;
	if(server->connfd >= 0)
		styxclosesocket(server->connfd);
	server->connfd = -1;
}

char *
styxwait(Styxserver *server)
{
	return styxwaitmsg(server);
}

char *
styxprocess(Styxserver *server)
{
	Client *c;
	int s;

	if(styxnewcall(server)){
		s = styxaccept(server);
		if(s >= 0){
			newclient(server, s);
			styxnewclient(server, s);
		}
	}
	for(c = server->clients; c != nil; ){
		Client *next = c->next;

		server->curc = c;
		if(c->fd >= 0 && styxnewmsg(server, c->fd))
			c->state |= CRECV;
		if(c->state&(CNREAD|CRECV|CDISC)){
			if(!(c->state&CDISC))
				do
					run(c);
				while((c->state&CNREAD) && !(c->state&CDISC));
			if(c->state&CDISC){
				styxfreeclient(server, c->fd);
				freeclient(c);
			}
		}
		c = next;
	}
	server->curc = nil;
	return nil;
}

Client*
styxclient(Styxserver *server)
{
	return server->curc;
}

Styxfile*
styxaddfile(Styxserver *server, Path pqid, Path qid, char *name, int mode, char *owner)
{
	Styxfile *f, *parent;

	parent = styxfindfile(server, pqid);
	if(parent == nil || (parent->d.qid.type&QTDIR) == 0)
		return nil;
	f = newfile(server, parent, 0, qid, name, mode, owner);
	return f;
}

Styxfile*
styxadddir(Styxserver *server, Path pqid, Path qid, char *name, int mode, char *owner)
{
	Styxfile *f, *parent;

	parent = styxfindfile(server, pqid);
	if(parent == nil || (parent->d.qid.type&QTDIR) == 0)
		return nil;
	f = newfile(server, parent, 1, qid, name, mode|DMDIR, owner);
	return f;
}

long
styxreadstr(ulong off, char *buf, ulong n, char *str)
{
	int size;

	size = strlen(str);
	if(off >= size)
		return 0;
	if(off+n > size)
		n = size-off;
	memmove(buf, str+off, n);
	return n;
}

Qid
styxqid(Path path, int isdir)
{
	Qid q;

	q.path = path;
	q.vers = 0;
	if(isdir)
		q.type = QTDIR;
	else
		q.type = 0;
	return q;
}

void
styxsetowner(char *name)
{
	eve = name;
}
