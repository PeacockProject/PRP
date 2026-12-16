#ifndef PRP_THEME_H
#define PRP_THEME_H

/* Shared PeacockOS recovery/OOBE palette (see DESIGN.md at the repo root).
   The on-device fbdev GUI and the desktop SDL simulator both include this
   file so their dark surfaces, accent roles and text contrast stay identical.
   Recovery and first boot deliberately use a dark, calm interface; the public
   site stays light. Instrument Serif heads the pages, Space Mono carries the
   UI copy, and Montserrat is only the built-in LVGL symbol glyph fallback. */

#define PK_BG      0x070B10   /* page background                  */
#define PK_PANEL   0x0E1620   /* raised surface (cards, dialogs)  */
#define PK_PANEL2  0x0B1219   /* sunken surface (log console)     */
#define PK_CREAM   0xF4F1E8   /* primary text                     */
#define PK_DIM     0x9AA7B3   /* secondary text                   */
#define PK_LINE    0x1C2733   /* subtle borders and separators    */
#define PK_TEAL    0x2BD4C4   /* primary action and connected     */
#define PK_TEALDK  0x123A36   /* pressed fill                     */
#define PK_WARN    0xE0A84C   /* caution copy                     */
#define PK_ERROR   0xE06C75   /* destructive and failure states   */

#endif
