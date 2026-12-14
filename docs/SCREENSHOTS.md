# Tortilla screenshots

Use these stable URLs to embed the current screenshots in documentation or
link to them from another site. The website and README use the same files.

| View | Windows | GTK 4 | Qt 6 |
| --- | --- | --- | --- |
| Commit log | [Windows log](https://tortillagit.org/screenshots/log-windows.webp) | [GTK log](https://tortillagit.org/screenshots/log-linux-gtk4.webp) | [Qt log](https://tortillagit.org/screenshots/log-linux-qt6.webp) |
| Commit dialog | | [Commit](https://tortillagit.org/screenshots/commit-linux-gtk4.webp) | |
| Blame | | [Blame](https://tortillagit.org/screenshots/blame-linux-gtk4.webp) | |
| Account settings | | [Accounts](https://tortillagit.org/screenshots/accounts-linux-gtk4.webp) | |
| Pull requests on branches | | | [PR labels](https://tortillagit.org/screenshots/pr-status-linux-qt6.webp) |
| Create pull request | | | [Create PR](https://tortillagit.org/screenshots/create-pr-linux-qt6.webp) |

## Updating a screenshot

Replace the WebP in the site's `public/screenshots/` directory. For example,
`log-windows.webp` supplies both the Windows log on the site and the README.
Keep the same view, platform and preferably dimensions. Check captions and
alt text if the content changes. Caches can delay updates.

## Naming and platform selection

Use `https://tortillagit.org/screenshots/<view>-<platform>.webp`.

- Views are `log`, `commit`, `blame`, `accounts`, `pr-status` (branch labels)
  and `create-pr` (the dialog).
- Platforms are `windows`, `linux-gtk4`, `linux-qt6` and `linux-gtk3`.
- Use lowercase and hyphens. Leave versions, dates and dimensions out.

To add a Windows commit screenshot, drop `commit-windows.webp` into that
directory and add its link above. The site checks for matching variants
when a screenshot approaches the viewport. Windows prefers Windows. Linux
keeps the view's default Linux toolkit when available, then tries GTK 4,
Qt 6 and GTK 3. If there is no match, the site shows another platform's
capture of the same view. Unknown platforms and browsers without JavaScript
use the page defaults.

External embeds, including the README, use a fixed platform URL. Retain the
old `/assets/shot-*.webp` copies for legacy links. Only the new URLs track
future replacements.
