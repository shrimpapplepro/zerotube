# Signing in to ZeroTube

You don't need to sign in. Search and playback work without an account, and so does
**For you**, which then shows what is popular in your country. Signing in adds your own
recommendations on **For you**, your **Subs**, and **History**, **Watch later** and
**Liked videos** on the Account tab.

This guide covers how signing in works, how to do it so it lasts, and what to do when it
stops working.

- [How it works](#how-it-works)
- [Why a private window](#why-a-private-window)
- [Step 1: open the sign-in page on the CardputerZero](#step-1-open-the-sign-in-page-on-the-cardputerzero)
- [Step 2: copy your cookies from a private window](#step-2-copy-your-cookies-from-a-private-window)
  - [Safari (Mac)](#safari-mac)
  - [Chrome, Edge, Brave](#chrome-edge-brave)
  - [Firefox](#firefox)
- [Step 3: send them to the device](#step-3-send-them-to-the-device)
- [Step 4: close the private window](#step-4-close-the-private-window)
- [How long it lasts](#how-long-it-lasts)
- [When the sign-in expires](#when-the-sign-in-expires)
- [Troubleshooting](#troubleshooting)
- [Privacy and security](#privacy-and-security)

## How it works

A CardputerZero can't show Google's sign-in page: there is no full browser, and Google
blocks sign-in from apps like this one. So ZeroTube borrows a sign-in you make in a browser on
your computer. That sign-in lives in the browser's **cookies** for youtube.com. You copy those
cookies to the device once, and from then on ZeroTube sends them with its requests, the way
your browser would.

## Why a private window

Google rotates a signed-in session's cookies every so often **while a browser is using that
session**. The browser gets the new ones and carries on, but the copy you gave ZeroTube is now
out of date. YouTube rejects it, sometimes within hours.

The fix is to give ZeroTube a session **no browser keeps using**:

1. Sign in to YouTube in a **private** (incognito) window.
2. Copy that window's cookies to the device.
3. **Close** the window. Its cookies are thrown away on your computer, and ZeroTube is left as
   the only user of that session, so nothing rotates it away.

Don't copy cookies from your normal browser window. That works at first, but it is the session
you keep using every day, so it expires again quickly.

## Step 1: open the sign-in page on the CardputerZero

1. Open ZeroTube and press **3** for the Account tab.
2. Select **Sign in with your phone or computer** (or **Sign in again …** if the sign-in
   expired) and press **OK**.
3. The screen shows a QR code and one or two addresses, such as `http://192.168.1.20:8791/`.
   The first is on your home network; a `100.x.x.x` address is the device's Tailscale address.

Open that address on your computer: the page itself walks you through Steps 2 to 4, with your
browser's instructions already expanded. This guide has the same steps with more detail.

Leave the device's screen open. The sign-in page only runs while it is showing. **Esc** closes it,
and it also closes by itself after a successful upload.

Your computer must be on the **same network** as the CardputerZero, or both must be on the
same **Tailscale** network.

## Step 2: copy your cookies from a private window

Pick your browser. Each way ends with something on your clipboard (or a file) that you paste
or upload in Step 3. The sign-in page understands all of them: a `cookies.txt` file, a copied
cURL command, a `Cookie:` header line, or rows copied from a browser's cookie table.

### Safari (Mac)

No extension is needed.

1. **Turn on the developer tools (once):** Safari > **Settings** > **Advanced**, tick
   **Show features for web developers**.
2. **File > New Private Window** (⇧⌘N).
3. Go to **youtube.com** and **sign in** with your Google account.
4. Open the **Web Inspector**: **Develop > Show Web Inspector** (⌥⌘I), then click the
   **Network** tab.
5. Reload the page (⌘R) so the list fills up.
6. Find the row whose **Type** is **document** and whose **Domain** is **www.youtube.com**.
   On the home page it is named after the page; on a video page it is called **watch**.
   Don't use the `.css`, `.js`, `watchtime` or `videoplayback` rows: they don't carry the
   full sign-in.
7. **Right-click that row > Copy as cURL.**

Safari doesn't show a `Cookie` line under the request's **Headers**; it keeps cookies on the
request's **Cookies** tab. Copying from there works too: open the row's **Cookies** tab, click
any row in the table, press **⌘A**, then **⌘C**.

### Chrome, Edge, Brave

1. Install the **Get cookies.txt LOCALLY** extension (open source; it never sends your
   cookies anywhere).
2. Let it run in private windows: open the extensions page (`chrome://extensions`,
   `edge://extensions` or `brave://extensions`), click **Details** on the extension and turn on
   **Allow in Incognito** (Edge: **Allow in InPrivate**).
3. Open an **Incognito** / **InPrivate** / **Private** window.
4. Go to **youtube.com** and **sign in**.
5. Click the extension's icon and choose **Export** (Netscape format) for youtube.com. It saves
   a `.txt` file.

No extension? The developer tools work as well: press **F12** (⌥⌘I on a Mac), open
**Network**, reload, right-click the first **www.youtube.com** row of type **document** >
**Copy > Copy as cURL (bash)**.

### Firefox

1. Open a **New Private Window** (⇧⌘P / Ctrl+Shift+P).
2. Go to **youtube.com** and **sign in**.
3. Open the developer tools (**F12**, or ⌥⌘I on a Mac) and click **Network**.
4. Reload the page, right-click the first **www.youtube.com** row of type **html** >
   **Copy Value** > **Copy as cURL**.

## Step 3: send them to the device

1. On the same computer (any window), open the address from the CardputerZero's screen, such
   as `http://192.168.1.20:8791/`. Scanning the QR code with a phone opens the same page.
2. **Paste** what you copied into the box, or **choose the file** the extension saved.
3. Press **Send to device**.

The page says **Signed in. You can close this page.** The CardputerZero leaves the sign-in
screen, shows your name and picture on the Account tab, and reloads **For you** and **Subs**
with your own videos.

If the page says **No signed-in YouTube cookies found**, see
[Troubleshooting](#troubleshooting).

## Step 4: close the private window

**Close the private window** (⌘W / Ctrl+W, or the window's close button).

Close it, but **don't sign out** in it. Signing out ends the session on Google's side, and
ZeroTube is signed out with it. Closing the window only throws away your computer's copy.

That's it. Don't open that session again, and don't import those cookies into a browser.

## How long it lasts

There's nothing to keep up. When YouTube refreshes a cookie in a reply, ZeroTube saves the new
one, so a session nobody else uses should keep working for months.

It ends early if:

- you change your Google password,
- you use **Sign out of all devices**, or remove the session under
  **Google Account > Security > Your devices** (it shows up there as a Mac or PC browser),
- Google's security checks decide to end it,
- you copy fresh cookies from your **everyday** browser window over it (that session rotates).

## When the sign-in expires

ZeroTube tells you:

| For you | Subs | Account |
| --- | --- | --- |
| ![For you with a red "Sign-in expired" note above popular videos](images/expired-for-you.png) | ![Subs saying "Sign-in expired"](images/expired-subs.png) | ![Account tab with "Sign in again" and "Sign out"](images/expired-account.png) |

- **For you** falls back to popular videos, with a red note above them.
- **Subs** says **Sign-in expired**.
- **Account** offers **Sign in again with your phone or computer** and **Sign out**. History,
  Watch later and Liked videos come back once you've signed in again.

Do Steps 1 to 4 again. It takes about two minutes.

## Troubleshooting

| What you see | What to do |
| --- | --- |
| The address doesn't open on your computer | The sign-in screen must still be showing on the CardputerZero. Check that the computer is on the same network (or Tailscale). Some guest and office networks block devices from reaching each other: use Tailscale there. |
| **No signed-in YouTube cookies found** | You copied the wrong row, or you weren't signed in yet. Copy the **document** row for **www.youtube.com** (Safari: **watch** on a video page), after signing in. |
| **Sign-in expired** again soon after | The cookies came from a window you kept using, or you signed out in it. Use a fresh private window and close it right after sending. |
| Signed in, but **For you** shows popular videos | Your YouTube watch history is off (or new), so YouTube has no recommendations for you. Subs and the Account lists still work. |
| **Sign-in expired** although you just signed in | Check the computer's clock and that the private window was signed in to the right account. Then try once more with a new private window. |

## Privacy and security

- **Treat the cookies like a password.** Anyone who has them can use your Google account the
  way your browser can. Don't paste them anywhere except the CardputerZero's own sign-in page,
  and don't share screenshots of them.
- **They stay on your network.** The sign-in page runs on the CardputerZero itself. Your
  cookies go straight from your computer to the device and nowhere else. The page is plain
  HTTP, so send them on a network you trust; over Tailscale the connection is encrypted.
- **The page is only open while you need it.** It runs while the sign-in screen is up and stops
  after one successful upload.
- **The device keeps only what it needs.** Only youtube.com and google.com cookies are kept,
  in `~/.config/zerotube/cookies.txt`, readable only by your user (mode 0600).
- **Sign out** on the Account tab deletes that file.
- **Lost the device?** Go to **Google Account > Security > Your devices** and sign out the
  session it used. That ends it everywhere.
