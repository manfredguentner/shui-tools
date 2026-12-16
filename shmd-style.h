#ifndef STYLE_H
#define STYLE_H

/* Headers: H1-H3 (fett+unterstrichen) und H4-H6 (unterstrichen) */
#define STYLE_H123_OPEN   "\033[1;4m"   /* Alternative: "\033[1;33m" */
#define STYLE_H123_CLOSE  "\033[22;24m" /* Alternative: "\033[22;39m" */
#define STYLE_H456_OPEN   "\033[4m"
#define STYLE_H456_CLOSE  "\033[24m"

/* Blockquotes & Listen */
#define STYLE_QUOTE_PRE   " > "         /* Alternative: "\033[90m│ \033[39m" */
#define STYLE_QUOTE_POST  ""            /* Alternative: "\033[39m" */
#define STYLE_BULLET      "- "          /* Alternative: "\033[33m•\033[39m " */

/* Trennlinien (---, ***, ___): 0 = entfernen, 1 = zeichnen */
#define STYLE_HR_SHOW     0
#define STYLE_HR_OPEN     "\033[90m"
#define STYLE_HR_STR      "────────────────────────────────────────"
#define STYLE_HR_CLOSE    "\033[39m"

/* Codeblöcke */
#define STYLE_FENCE_OPEN  "\033[1m...\033[0m"
#define STYLE_FENCE_CLOSE "\033[1m...\033[0m"
#define STYLE_CODEBLK_ON  ""            /* Alternative: "\033[36m" */
#define STYLE_CODEBLK_OFF ""            /* Alternative: "\033[39m" */

/* Inline-Stile (spezifische Resets, damit äußere Styles erhalten bleiben) */
#define STYLE_BOLD_ON     "\033[1m"
#define STYLE_BOLD_OFF    "\033[22m"
#define STYLE_ITALIC_ON   "\033[3m"
#define STYLE_ITALIC_OFF  "\033[23m"
#define STYLE_STRIKE_ON   "\033[9m"
#define STYLE_STRIKE_OFF  "\033[29m"
/* 1;3;4m$code[$1]\e[22;23;24m */
#define STYLE_CODE_ON     "\033[1;3;4m"     /* Alternative: "\033[36m" */
#define STYLE_CODE_OFF    "\033[22;23;24m"    /* Alternative: "\033[39m" */

/* Links: Text (URL) */
#define STYLE_LINK_URL_ON  ""           /* Alternative: "\033[34m" */
#define STYLE_LINK_URL_OFF ""           /* Alternative: "\033[39m" */

/* Tabellen */
#define STYLE_TBL_SEP      " | "        /* Alternative: " │ " */
#define STYLE_TBL_RULE_ON  ""           /* Alternative: "\033[90m" */
#define STYLE_TBL_RULE_OFF ""           /* Alternative: "\033[39m" */
#define STYLE_TBL_RULE_CH  "-"          /* Alternative: "─" */
#define STYLE_TBL_CROSS    "-+-"        /* Alternative: "─┼─" */
#define STYLE_TBL_HDR_ON   ""           /* Alternative: "\033[1m" */
#define STYLE_TBL_HDR_OFF  ""           /* Alternative: "\033[22m" */

#endif /* STYLE_H */
