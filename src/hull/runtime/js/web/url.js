// SPDX-License-Identifier: AGPL-3.0-or-later
{
    const ports = new Map([["http","80"],["https","443"],["ftp","21"],["ws","80"],["wss","443"],["file",""]]);
    const records = new WeakMap();
    function invalid() { throw new TypeError("Invalid or unsupported URL"); }
    function record(u) { return records.get(u) || invalid(); }
    const clean = s => s.replace(/[\t\n\r]/g,"");
    const trim = s => clean(s.replace(/^[\0- ]+|[\0- ]+$/g,""));
    function escape(s,set) {
        return s.replace(set, c => encodeURIComponent(c).replace(/^[!'()*]$/, x =>
            "%" + x.charCodeAt(0).toString(16).toUpperCase()));
    }
    const opaque = s => escape(s, /[^\x20-\x7e]/gu);
    const pathEscape = s => escape(s, /[^\x21-\x7e]|["#<>?^\x60{}]/gu);
    const user = s => escape(pathEscape(s), /[\/:;=@\[\\\]|]/g);
    const fragment = s => escape(s, /[^\x21-\x7e]|["<>\x60]/gu);
    const query = (s,special) => escape(s, special ? /[^\x21-\x7e]|["#'<>]/gu : /[^\x21-\x7e]|["#<>]/gu);
    function ipv4(s) {
        const parts = s.replace(/\.$/,"").split(".");
        if (!/^(?:[0-9]+|0x[0-9a-f]*)$/.test(parts[parts.length-1])) return s;
        if (parts.length > 4) invalid();
        let value = 0;
        parts.forEach((v,i) => {
            const hex = v.startsWith("0x"), oct = !hex && v.length>1 && v[0]==="0";
            if (!(hex ? /^0x[0-9a-f]*$/ : oct ? /^0[0-7]+$/ : /^[0-9]+$/).test(v)) invalid();
            const n = hex && v==="0x" ? 0 : parseInt(v,hex?16:oct?8:10);
            const last = i===parts.length-1;
            if (n >= (last ? 256**(4-i) : 256)) invalid();
            value += last ? n : n*256**(3-i);
        });
        return [24,16,8,0].map(n => (value>>>n)&255).join(".");
    }
    function ipv6(s) {
        if (!s.endsWith("]")) invalid();
        const halves = s.slice(1,-1).split("::");
        if (halves.length>2) invalid();
        const chunks = halves.map(h => h ? h.split(":") : []);
        let tail = chunks[chunks.length - 1];
        if (tail.length && tail[tail.length - 1].includes(".")) {
            const bytes = tail.pop().split(".");
            if (bytes.length !== 4 || bytes.some(v => !/^(?:0|[1-9][0-9]*)$/.test(v) || +v > 255)) invalid();
            tail.push(((+bytes[0] << 8) | +bytes[1]).toString(16));
            tail.push(((+bytes[2] << 8) | +bytes[3]).toString(16));
        }
        const [left,right=[]] = chunks.map(h => h.map(v => {
            if (!/^[\da-f]{1,4}$/i.test(v)) invalid();
            return parseInt(v,16).toString(16);
        }));
        const gap = 8-left.length-right.length;
        if (halves.length===1 ? gap!==0 : gap<1) invalid();
        const a = left.concat(Array(gap).fill("0"),right);
        let best=-1, len=1;
        for (let i=0; i<8;) {
            if (a[i]!=="0") { i++; continue; }
            const start=i;
            while (a[i]==="0") i++;
            if (i-start>len) { best=start; len=i-start; }
        }
        return "["+(best<0 ? a.join(":") : a.slice(0,best).join(":")+"::"+a.slice(best+len).join(":"))+"]";
    }
    function hostname(s, scheme) {
        if (s.startsWith("[")) return ipv6(s);
        if (!ports.has(scheme)) {
            if (/[\0\t\n\r #\/:<>?@\[\\\]^|]/.test(s)) invalid();
            return opaque(s);
        }
        s = decode(s).toLowerCase();
        if (scheme==="file" && (!s || s==="localhost")) return "";
        // No IDNA tables in this profile. Refuse non-ASCII and unvalidated A-labels.
        if (!s || /[^\x21-\x7e]|[#%\/:<>?@\[\\\]^|]|(?:^|\.)xn--/.test(s)) invalid();
        return ipv4(s);
    }
    function port(s,scheme) {
        if (!/^\d*$/.test(s) || +s>65535) invalid();
        return !s || String(+s)===ports.get(scheme) ? "" : String(+s);
    }
    function host(r,s,only=false,setter=false) {
        const i=s.indexOf(":",s.startsWith("[") ? s.indexOf("]")+1 : 0);
        if (i>=0 && (only || r.scheme==="file")) invalid();
        const h=hostname(i<0?s:s.slice(0,i),r.scheme);
        if (!h && (r.username || r.password || r.port || i>=0)) invalid();
        if (i>=0 && s.slice(i+1)) {
            let digits = s.slice(i+1);
            if (setter) digits = (/^[0-9]*/.exec(digits) || [""])[0];
            // A setter state override with no collected digits leaves the old port.
            if (!setter || digits) {
                try { r.port=port(digits,r.scheme); }
                catch(e) { if (!setter) throw e; }
            }
        }
        r.hostname=h;
    }
    function path(r,s) {
        if (!s && !ports.has(r.scheme) && r.hostname!==null) return "";
        const parts=s.replace(/^\//,"").split("/"), out=[];
        parts.forEach((v,i) => {
            const dot=v.replace(/%2e/ig,".");
            if (dot==="." || dot==="..") {
                if (dot===".." && !(r.scheme==="file" && out.length===1 && /^[a-z]:$/i.test(out[0]))) out.pop();
                if (i===parts.length-1) out.push("");
            } else {
                if (r.scheme==="file" && !out.length && /^[a-z]\|$/i.test(v)) v=v[0]+":";
                out.push(pathEscape(v));
            }
        });
        return "/"+out.join("/");
    }
    function parse(input,base) {
        let s=trim(input);
        const m=/^([a-z][a-z0-9+.-]*):/i.exec(s);
        if (!m && !base) invalid();
        const scheme=m?m[1].toLowerCase():base.scheme, special=ports.has(scheme);
        if (m) s=s.slice(m[0].length);
        const i=s.indexOf("#"), hash=i<0?null:fragment(s.slice(i+1));
        if (i>=0) s=s.slice(0,i);
        const j=s.indexOf("?"), search=j<0?null:query(s.slice(j+1),special);
        if (j>=0) s=s.slice(0,j);
        if (special) s=s.replace(/\\/g,"/");
        const fileDrive = scheme === "file" && /^[a-z][:\|](?:\/|$)/i.test(s);
        const relative=!m || (special && base && scheme===base.scheme && !s.startsWith("//"));
        if (relative && !s.startsWith("//") && fileDrive && base) {
            // File drive state keeps the base authority while replacing its path.
            const r={...base,hash,search,opaque:false};
            r.pathname=path(r,"/"+s);
            return r;
        }
        if (relative && !s.startsWith("//") && !fileDrive) {
            if (base.opaque && (s || search!==null || hash===null)) invalid();
            const r={...base,hash};
            if (s || search!==null) r.search=search;
            if (s) {
                let target=s.startsWith("/")?s:base.pathname.slice(0,base.pathname.lastIndexOf("/")+1)+s;
                if (scheme==="file" && s.startsWith("/") &&
                    /^\/[a-z]:\//i.test(base.pathname) && !/^\/[a-z][:\|](?:\/|$)/i.test(s))
                    target="/"+base.pathname.slice(1,3)+s;
                r.pathname=path(r,target);
            }
            return r;
        }
        const r={scheme,username:"",password:"",hostname:null,port:"",search,hash,opaque:false};
        if (scheme==="file" && /^\/\/[a-z][:\|](?:\/|$)/i.test(s)) {
            // File authority state interprets a drive letter as the first path segment.
            r.hostname="";
            r.pathname=path(r,s.slice(2));
            return r;
        }
        if (s.startsWith("//") || (special && scheme!=="file")) {
            s=special && scheme!=="file" ? s.replace(/^\/+/, "") : s.slice(2);
            let end=s.indexOf("/");
            if (end<0) end=s.length;
            let authority=s.slice(0,end);
            s=s.slice(end);
            const at=authority.lastIndexOf("@");
            if (at>=0) {
                if (scheme==="file" || at===authority.length-1) invalid();
                const info=authority.slice(0,at), colon=info.indexOf(":");
                r.username=user(colon<0?info:info.slice(0,colon));
                if (colon>=0) r.password=user(info.slice(colon+1));
                authority=authority.slice(at+1);
            }
            host(r,authority);
        } else if (scheme==="file") r.hostname="";
        else if (!s.startsWith("/")) r.opaque=true;
        r.pathname=r.opaque ? opaque(s).replace(/ $/,"%20") : path(r,s);
        return r;
    }
    const authority=r => (r.hostname || "")+(r.port?":"+r.port:"");
    function href(r) {
        const auth=r.username || r.password ? r.username+(r.password?":"+r.password:"")+"@" : "";
        const prefix=r.hostname!==null ? "//"+auth+authority(r) : !r.opaque && r.pathname.startsWith("//")?"/.":"";
        return r.scheme+":"+prefix+r.pathname+(r.search===null?"":"?"+r.search)+(r.hash===null?"":"#"+r.hash);
    }
    function checked(r) { string(href(r)); return r; }
    function read(input,base) {
        input=usv(input);
        return checked(parse(input,base===undefined?undefined:parse(usv(base))));
    }
    function replace(slot,r) {
        checked(r);
        const list=parseForm(r.search || "");
        state(slot.params).list=list;
        slot.r=r;
    }
    function mutate(u,key,input) {
        const slot=record(u), value=usv(input), r={...slot.r};
        const special=ports.has(r.scheme);
        let s=clean(value);
        try {
            switch(key) {
            case "protocol": {
                const scheme=s.split(":")[0].toLowerCase();
                if (!/^[a-z][a-z0-9+.-]*$/.test(scheme) || ports.has(scheme)!==special ||
                    (scheme==="file" && (r.port || r.username || r.password)) ||
                    (r.scheme==="file" && !r.hostname)) return;
                r.scheme=scheme;
                r.port=port(r.port,scheme);
                break;
            }
            case "username": case "password": case "port":
                if (!r.hostname || r.scheme==="file") return;
                if (key==="port") {
                    // Empty input clears; input reduced to empty by tab/newline
                    // stripping leaves the existing port under a state override.
                    if (value !== "" && s === "") return;
                    if (s && !/^\d/.test(s)) return;
                    r.port=port(s.match(/^\d*/)[0],r.scheme);
                } else r[key]=user(value);
                break;
            case "host": case "hostname":
                if (r.opaque) return;
                host(r,s.split(special?/[\\/?#]/:/[/?#]/)[0],key==="hostname",true);
                break;
            case "pathname":
                if (r.opaque) return;
                r.pathname=path(r,special?s.replace(/\\/g,"/"):s);
                break;
            case "search":
                r.search=value?query(clean(value.replace(/^\?/,"")),special):null;
                replace(slot,r);
                return;
            case "hash": r.hash=value?fragment(clean(value.replace(/^#/,""))):null;
            }
        } catch(e) { if (e instanceof TypeError) return; throw e; }
        slot.r=checked(r);
    }
    class URL {
        constructor(input,base=undefined) {
            required(arguments,1);
            const slot={params:new URLSearchParams()};
            replace(slot,read(input,base));
            state(slot.params).update=s => { slot.r=checked({...slot.r,search:s||null}); };
            records.set(this,slot);
        }
        static parse(input,base=undefined) {
            required(arguments,1);
            input=usv(input);
            if (base!==undefined) base=usv(base);
            try { return new URL(input,base); }
            catch(e) { if (e instanceof TypeError) return null; throw e; }
        }
        static canParse(input,base=undefined) { required(arguments,1); return URL.parse(input,base)!==null; }
        get href() { return href(record(this).r); }
        set href(v) { replace(record(this),read(v)); }
        get origin() {
            const r=record(this).r;
            if (r.scheme==="blob") {
                // A blob URL inherits the origin of its parsed embedded URL.
                try {
                    const inner=parse(r.pathname);
                    return (inner.scheme==="http" || inner.scheme==="https") ?
                        inner.scheme+"://"+authority(inner) : "null";
                } catch(e) { if (e instanceof TypeError) return "null"; throw e; }
            }
            return ports.has(r.scheme) && r.scheme!=="file" ? r.scheme+"://"+authority(r) : "null";
        }
        get searchParams() { return record(this).params; }
        toJSON() { return href(record(this).r); }
        toString() { return href(record(this).r); }
    }
    for (const k of ["protocol","username","password","host","hostname","port","pathname","search","hash"])
        Object.defineProperty(URL.prototype,k,{
            configurable:true,
            get() {
                const r=record(this).r;
                if (k==="protocol") return r.scheme+":";
                if (k==="host") return authority(r);
                if (k==="search" || k==="hash") return r[k] ? (k==="search"?"?":"#")+r[k] : "";
                return r[k] || "";
            },
            set(v) { mutate(this,k,v); }
        });
    expose(URL);
}
