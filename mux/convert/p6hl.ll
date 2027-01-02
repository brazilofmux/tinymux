%{
#include "omega.h"
#include "p6hgame.h"
#include "p6hl.tab.hpp"
%}

%option 8bit
%option noyywrap
%option prefix="p6hl"

%x pattern
%%

\#-?[0-9]+     {
                   p6hllval.i = atoi(p6hltext+1);
                   return DBREF;
               }
\#[Ff][Aa][Ll][Ss][Ee] {
                   return BOOLFALSE;
               }
\#[Tt][Rr][Uu][Ee] {
                   return BOOLTRUE;
               }
\=             {
                   return '=';
               }
\+             {
                   return '+';
               }
\@             {
                   return '@';
               }
\$             {
                   return '$';
               }
\&             {
                   return '&';
               }
\|             {
                   return '|';
               }
\!             {
                   return '!';
               }
\:             {
                   BEGIN(pattern);
                   return ':';
               }
\/             {
                   BEGIN(pattern);
                   return '/';
               }
\^             {
                   BEGIN(pattern);
                   return '^';
               }
\(             {
                   return '(';
               }
\)             {
                   return ')';
               }
[^()=+@$&|!:/^\n\t ]+  {
                   p6hllval.p = StringClone(p6hltext);
                   return LTEXT;
               }
<pattern>[^()&|]+  {
                   // The rest is text, which can have spaces and the other
                   // characters.  The spaces around it do not count.
                   //
                   BEGIN(INITIAL);
                   char *p = p6hltext + strspn(p6hltext, " \t\n");
                   size_t n = strlen(p);
                   while (  0 < n
                         && NULL != strchr(" \t\n", p[n-1]))
                   {
                       n--;
                   }
                   p6hllval.p = StringCloneLen(p, n);
                   return LTEXT;
               }
<pattern>[()&|]  {
                   yyless(0);
                   BEGIN(INITIAL);
               }
[\n\t ]+       /* ignore whitespace */ ;
%%

extern P6H_LOCKEXP *g_p6hKeyExp;
int p6hlparse();

P6H_LOCKEXP *p6hl_ParseKey(char *pKey)
{
    delete g_p6hKeyExp;
    g_p6hKeyExp = NULL;

    YY_BUFFER_STATE bp = p6hl_scan_string(pKey);
    p6hl_switch_to_buffer(bp);
    BEGIN(INITIAL);
    P6H_LOCKEXP *ple = NULL;
    if (p6hlparse())
    {
        delete g_p6hKeyExp;
    }
    else
    {
        ple = g_p6hKeyExp;
    }
    p6hl_delete_buffer(bp);
    g_p6hKeyExp = NULL;
    return ple;
}
