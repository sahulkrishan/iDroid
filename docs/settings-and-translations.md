<!-- SPDX-License-Identifier: GPL-3.0-or-later -->
# Settings and translations

## Where does a new setting go?

Give it one home in the Android launcher's [SettingsActivity](../app/src/dev/idroid/panel/SettingsActivity.java).
Its first page lists the categories and each one is a page of its own (a `Page` and its
method). Group by what the person wants to do. Keep everyday controls first, advanced
choices in a labelled group below them and feedback within reach without enabling a
developer mode.

Add a row to the page it belongs to, beside its peers.

| Page | Examples | When to show it |
| --- | --- | --- |
| Device (`device`) | Switch system, safe mode, watch charger, serial number, download connections, Sileo, delete a system | All devices. Safe mode and Sileo only on iPhone, charger only on Watch |
| Display and graphics (`display`) | Interface size, rendering quality, cutout, brightness, refresh rate, performance overlay, advanced graphics | All devices. Size, quality and cutout only on iPhone. Driver choices only in builds carrying a bundled Mesa driver (Turnip or PanVK) |
| Navigation and input (`controls`) | Quick actions, floating button, picture in picture, Android bars, iPad zoom, Mac touch input | iPhone, iPad and Mac. Check PiP support and the Android version for the respective controls |
| Apps and files (`apps`) | Install an IPA, install history, iDroid Assistant, clipboard, shared Android folder, extract Mac apps, Mac Downloads | iPhone, iPad and Mac. Clipboard only on iPhone. Mac only shows DMG extraction and Downloads |
| Hardware and permissions (`hardware`) | Camera, microphone, system sound effects, location permission, local network | iPhone and iPad, and any device on Android 17+ for the local network. Camera and audio only on iPhone |
| Language (`language`) | App language, guest system language | All devices. Guest language only on iPhone and iPad |
| Feedback and diagnostics (`support`) | Feedback, share logs, network check, developer diagnostics | All devices. Network check and app crash reports only on iPhone and iPad |
| About and updates (`about`) | Version, updates, beta builds, project links, licenses | All devices |

**Desktop on a computer** (Mac) and **Shut down all instances** stay on the first page.
A page with nothing to show for the running device is left out: list it in `available`,
which is also asked of a page restored after the device changed.

- Prefer **Settings → category → control**. Reserve another page for a real task such
  as reading a license. A new top-level category needs a reason the existing ones do
  not fit. Hide empty groups. Check availability again on a shortcut or restored page.
- Shortcuts should open the same page or call the same handler. Keep saved names and
  preference keys independent of visible text. Back goes to the parent, then out of
  Settings. Check both system Back and the back button. Update help, issue templates
  and troubleshooting instructions when a path changes.
- Say what a control does or show its current value. Keep warnings, consent and
  confirmations in the action itself. Use the optional information button for a
  longer explanation of scope, when a change applies, how to undo it or what data
  would be shared.

On the **Language** page, **App language** offers the system default
and the translated languages listed in [AppLanguage](../app/src/dev/idroid/panel/AppLanguage.java);
it changes only this app's interface through wrapped contexts and leaves the guest's
preferences alone. On iOS, **Guest system language** defaults to **Follow Android**, which
passes Android's languages to `Locales.apply`; choosing a language there is the only way
to override the guest's language and region, at the next boot. `Locales.apply` also adds
the simple keyboards it names by language and region; Japanese and Chinese input methods
stay configured in iOS Settings.

The refresh rate row uses the shared [Ui](../app/src/dev/idroid/panel/Ui.java) helper.

```java
ui.row(rate, getString(R.string.settings_refresh), getString(refresh.detail),
        R.string.settings_refresh_help, v -> chooseRefreshMode(refresh));
```

The row opens the chooser. The separate button only opens a message. Its accessible
name includes the translated row title. Use the shorter overload for a self-explanatory row.

## New text anywhere in the Android app

1. Add complete English messages to `app/res/values/`, preferably in the feature's
   XML file. Include dialog text, errors, accessibility descriptions and notification
   text. Use stable resource names. Keep protocol values, paths and diagnostic codes
   separate from the words the user reads.
2. Use `R.string`, `getString` with numbered arguments, or `getText` for styled text.
   Give translators whole sentences so they can move arguments. Avoid branching on
   language or joining translated fragments in Java.
3. Add reviewed translations where available. Android [selects resources](https://developer.android.com/guide/topics/resources/localization)
   for the user's language preferences and falls back to the default text when no
   translation matches. A new resource becomes available to every locale immediately.
   Missing translations still need people to write them.

## Contribute a language

Run `python3 scripts/check-translations.py --missing values-es` for a list of source
files and keys, even before the Spanish directory exists. Follow the same steps for
another locale, e.g. `values-fr`, `values-pt-rBR` or `values-b+zh+Hant`.

For example, a translation of the information button goes in
`app/res/values-es/settings_help.xml`.

```xml
<!-- SPDX-License-Identifier: GPL-3.0-or-later -->
<resources>
    <string name="settings_help_button">Ayuda sobre %1$s</string>
</resources>
```

- Keep the keys, formatting arguments, markup and array order. A numbered argument
  can move. A literal percent sign in formatted text is `%%`. Preserve device names
  such as `iPhone` and `iOS` where [Device.words](../app/src/dev/idroid/panel/Device.java)
  substitutes the selected device. Omit untranslated keys. Avoid copying English
  placeholders into new locales just to reach full coverage.
- A translation-only PR can cover one feature. Include the locale, tested screens
  and remaining gaps. Follow the [sign-off rules](../CONTRIBUTING.md#sign-off-developer-certificate-of-origin).
- Add a reviewed language to `AppLanguage.TAGS` and its native name to
  `AppLanguage.NATIVE_NAMES` when it should appear in Settings → Language. Offered
  languages should have a complete translation. Check the proposed locale with
  `--require-complete` before adding it to the picker. This
  project builds with aapt2, without Gradle, and uses `AppLanguage` rather than a
  manifest locale config. Keep the Android UI language separate from the system
  preferences passed to the guest by `Locales.apply` and `fwprep locale`: App language
  changes only the app, while the separate Guest system language row defaults to
  Follow Android and is the explicit guest override.

## Checks

```sh
python3 scripts/check-translations.py
python3 tests/android/test_translations.py
# Optional: require full coverage for a particular locale (here, Simplified Chinese).
python3 scripts/check-translations.py --require-complete values-zh
```

The Test workflow checks `string` and `string-array` resources in the default and
language-only directories. It rejects empty text, duplicates, translations without a matching
default, translations of non-translatable keys, incompatible format arguments and
array length changes. Use simple conversions like `%1$s` and `%2$d`. Extend the check
and its tests before introducing flags, field widths or precision. Mark plain text
that looks like a format string with `formatted="false"`. Missing translations only fail
with `--require-complete`. This counts keys present in each named directory, before fallback.

Review placement and wording separately. Test the applicable device types and one
unsupported case. Check a long translation, large text, screen reader focus and, for
right-to-left languages, direction and button order. Open and dismiss help without
changing the setting or collecting data. Check the primary action still works. Try a
missing translation and a language change. Verify that changing App language leaves
guest preferences alone, and that changing Guest system language takes effect on the
guest at the next boot.
