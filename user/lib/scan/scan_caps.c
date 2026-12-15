/* ScanCaps / Status / Job XML parsing for HP LEDM. */

#include "scan_internal.h"

static const char *find_mem(const char *p, const char *end, const char *needle)
{
	unsigned int n = 0;

	while (needle[n])
		n++;
	if (!n || (unsigned int)(end - p) < n)
		return 0;
	while (p + n <= end) {
		unsigned int i = 0;
		while (i < n && p[i] == needle[i])
			i++;
		if (i == n)
			return p;
		p++;
	}
	return 0;
}

static int tag_text(const char *start, const char *end, const char *tag,
		    char *out, unsigned int cap)
{
	const char *open = "<";
	const char *close = "</";
	char name[64];
	unsigned int tn = 0, n = 0;
	const char *p, *q;

	while (tag[tn] && tn + 1 < sizeof(name)) {
		name[tn] = tag[tn];
		tn++;
	}
	name[tn] = '\0';
	p = find_mem(start, end, open);
	while (p) {
		p++;
		if (p + tn + 1 <= end && (p - 1)[1] != '/' && p[tn] == '>' &&
		    find_mem(p, p + tn + 1, name) == p) {
			q = p + tn + 1;
			while (q < end && *q != '<' && n + 1 < cap)
				out[n++] = *q++;
			out[n] = '\0';
			return 0;
		}
		{
			const char *next = find_mem(p, end, open);
			if (!next)
				break;
			p = next;
		}
	}
	(void)close;
	return -1;
}

static int parse_uint_text(const char *start, const char *end,
			   const char *tag, unsigned int *out)
{
	char buf[32];
	const char *p;
	unsigned int v = 0;
	int any = 0;

	if (tag_text(start, end, tag, buf, sizeof(buf)) != 0)
		return -1;
	p = buf;
	while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n')
		p++;
	while (*p >= '0' && *p <= '9') {
		v = v * 10 + (unsigned int)(*p - '0');
		any = 1;
		p++;
	}
	if (!any)
		return -1;
	*out = v;
	return 0;
}

static void add_res(struct scan_caps *c, unsigned int r)
{
	int i;

	if (!r)
		return;
	for (i = 0; i < c->n_resolutions; i++)
		if (c->resolutions[i] == r)
			return;
	if (c->n_resolutions >= SCAN_MAX_RESOLUTIONS)
		return;
	i = c->n_resolutions;
	while (i > 0 && c->resolutions[i - 1] > r) {
		c->resolutions[i] = c->resolutions[i - 1];
		i--;
	}
	c->resolutions[i] = r;
	c->n_resolutions++;
}

int scan_parse_caps(const char *xml, unsigned int len, struct scan_caps *c)
{
	const char *start = xml;
	const char *end = xml + len;
	const char *ce, *ce_end, *pl, *pl_end, *q;

	if (!c)
		return -1;
	for (unsigned int i = 0; i < sizeof(*c); i++)
		((unsigned char *)c)[i] = 0;
	if (!xml || !len)
		return -1;

	tag_text(start, end, "ModelName", c->model, sizeof(c->model));

	ce = find_mem(start, end, "<ColorEntries>");
	if (ce) {
		ce_end = find_mem(ce, end, "</ColorEntries>");
		if (!ce_end)
			ce_end = end;
		q = ce;
		while ((q = find_mem(q, ce_end, "<ColorType>")) != 0) {
			const char *v = q + 11;
			const char *ve = find_mem(v, ce_end, "</ColorType>");

			if (!ve)
				break;
			if (ve - v == 2 && v[0] == 'K' && v[1] == '1')
				c->lineart = 1;
			else if (ve - v >= 5 && v[0] == 'G' && v[1] == 'r' &&
				 v[2] == 'a' && v[3] == 'y')
				c->gray = 1;
			else if (ve - v >= 6 && v[0] == 'C' && v[1] == 'o' &&
				 v[2] == 'l' && v[3] == 'o')
				c->color = 1;
			q = ve + 1;
		}
	}
	if (!c->color && !c->gray && !c->lineart) {
		c->color = c->gray = 1;
	}

	pl = find_mem(start, end, "<Platen>");
	if (pl) {
		c->flatbed = 1;
		pl_end = find_mem(pl, end, "</Platen>");
		if (!pl_end)
			pl_end = end;
		(void)parse_uint_text(pl, pl_end, "MinWidth", &c->min_w);
		(void)parse_uint_text(pl, pl_end, "MinHeight", &c->min_h);
		(void)parse_uint_text(pl, pl_end, "MaxWidth", &c->max_w);
		(void)parse_uint_text(pl, pl_end, "MaxHeight", &c->max_h);
		{
			const char *sr = find_mem(pl, pl_end,
						  "<SupportedResolutions>");
			const char *sre = sr ?
				find_mem(sr, pl_end, "</SupportedResolutions>") :
				0;

			if (sr) {
				if (!sre)
					sre = pl_end;
				q = sr;
				while ((q = find_mem(q, sre,
						     "<XResolution>")) != 0) {
					unsigned int r = 0;
					const char *v = q + 13;

					while (v < sre && *v >= '0' && *v <= '9') {
						r = r * 10 +
						    (unsigned int)(*v - '0');
						v++;
					}
					add_res(c, r);
					q = v;
				}
			}
		}
	}
	if (find_mem(start, end, "<Adf>"))
		c->adf = 1;
	if (!c->n_resolutions) {
		add_res(c, 150);
		add_res(c, 300);
	}
	if (!c->max_w)
		c->max_w = 2550;
	if (!c->max_h)
		c->max_h = 3300;
	return 0;
}

int scan_parse_status(const char *xml, unsigned int len)
{
	const char *end = xml + len;
	char buf[40];
	const char *p;

	if (tag_text(xml, end, "ScannerState", buf, sizeof(buf)) != 0)
		return -1;
	if (buf[0] == 'I' && buf[1] == 'd' && buf[2] == 'l')
		return 0;
	p = buf;
	while (*p) {
		if (p[0] == 'B' && p[1] == 'u' && p[2] == 's' && p[3] == 'y')
			return 1;
		p++;
	}
	return -1;
}

int scan_parse_job(const char *xml, unsigned int len,
		   char *binary_url, unsigned int url_cap)
{
	const char *end = xml + len;
	char url[160];
	unsigned int n = 0;

	if (binary_url && url_cap)
		binary_url[0] = '\0';
	if (find_mem(xml, end, "CanceledByDevice") ||
	    find_mem(xml, end, "CanceledByClient") ||
	    find_mem(xml, end, ">Canceled<"))
		return 2;
	if (tag_text(xml, end, "BinaryURL", url, sizeof(url)) == 0) {
		while (url[n] && n + 1 < url_cap) {
			binary_url[n] = url[n];
			n++;
		}
		if (binary_url && url_cap)
			binary_url[n] = '\0';
		return 1;
	}
	if (find_mem(xml, end, ">Completed<"))
		return 3;
	return 0;
}
