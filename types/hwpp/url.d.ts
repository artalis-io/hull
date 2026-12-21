// SPDX-License-Identifier: AGPL-3.0-or-later
interface URL { href:string; readonly origin:string; protocol:string; username:string; password:string; host:string; hostname:string; port:string; pathname:string; search:string; readonly searchParams:URLSearchParams; hash:string; toString():string; toJSON():string; }
declare var URL: { readonly prototype: URL; new(input:string,base?:string):URL; canParse(input:string,base?:string):boolean; parse(input:string,base?:string):URL|null; };
