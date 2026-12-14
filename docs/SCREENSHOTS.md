# Tortilla screenshots

Use these stable URLs to embed the current screenshots in documentation or
link to them from another site. The website and README use the same files.

| View | Windows | GTK 4 | Qt 6 |
| --- | --- | --- | --- |
| Commit log | [Windows log](https://tortillagit.org/assets/shot-windows-log.webp) | [GTK log](https://tortillagit.org/assets/shot-gtk4-log.webp) | [Qt log](https://tortillagit.org/assets/shot-qt6-log.webp) |
| Commit dialog | | [Commit](https://tortillagit.org/assets/shot-gtk4-commit.webp) | |
| Blame | | [Blame](https://tortillagit.org/assets/shot-gtk4-blame.webp) | |
| Account settings | | [Accounts](https://tortillagit.org/assets/shot-gtk4-accounts.webp) | |
| Pull requests on branches | | | [PR labels](https://tortillagit.org/assets/shot-qt6-prs.webp) |
| Create pull request | | | [Create PR](https://tortillagit.org/assets/shot-qt6-pullrequest.webp) |

## Updating a screenshot

Replace the corresponding WebP file in the website's `public/assets/`
directory. Keep the filename and show the same view and toolkit. For example,
replacing `shot-windows-log.webp` updates the main README screenshot and the
Windows log on the website. No README edit is needed.

Keep the same dimensions where practical to avoid layout shifts while the
page loads. If the content changes, check the caption and alt text. The site
allows four hours of caching, and image proxies may keep older copies longer.

## Adding a view

Use `https://tortillagit.org/assets/shot-<toolkit>-<view>.webp` with lowercase
names. Use `windows`, `gtk4` or `qt6` for the existing toolkits. Reuse the
same view name across toolkits and add the link to the table above.
Keep dates, versions and dimensions out of the URL. Preserve published paths
so existing embeds keep working.
