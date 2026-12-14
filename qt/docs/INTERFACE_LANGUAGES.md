# Dinero desktop languages

Choose **Settings → Language → Interface language**. Each choice uses the
language's own name. Restart Dinero to apply it. A restart pauses mining and
synchronization while the application and its local node restart. You can
choose **Later** to keep working.

English is the initial language on every system. It is also the fallback for
a missing message or an unavailable saved language. Switching back to English
uses the same picker. The first-run dialog for older data can save a language
choice before the wallet opens.

## What stays the same

- Amounts use a period as the decimal separator. Check the full address, amount,
  network fee and total before approving a payment.
- Recovery words stay in the original English BIP39 word list and order. Use
  the exact words you wrote down. If the wallet used an additional BIP39
  passphrase, you need that exact passphrase too. The password for opening an
  encrypted wallet serves a different purpose.
- Keep a separate wallet backup for imported keys. Words from one seed cannot
  recover keys imported from another seed.
- Addresses, payment URIs, hashes, RPC method names, scripts, example commands,
  CSV field names and units such as DIN and una/vB keep their technical meaning.
  The interface may display raw daemon diagnostics and miner output in English.
- Arabic, Persian and Urdu mirror the main interface. Addresses, number fields,
  recovery words and technical input remain left to right. Direction controls
  in a translated description apply to display only.

## Maintaining a language

Keep the English source in Qt translation calls. Put whole sentences in the
catalog and use numbered placeholders for runtime values. Use stable item data
for actions, service state and filters. Keep HTML markup, technical examples
and placeholder counts intact. Avoid deriving a protocol value from a visible
label. Use separate contexts when a word has different meanings on two pages.

Register a new locale in `src/i18n.cpp`, add a licensed flag to the language
resources, add its `translations/dinero_<code>.ts` and update the expected
languages in `tests/test_i18n.cpp`. Configure CMake again after adding a catalog.
The normal build compiles and embeds the catalogs with Qt Linguist Tools.

Run the following from the repository root with the Qt build dependencies
installed.

```sh
cmake -S qt -B build-qt -DBUILD_TESTING=ON -DDIN_ENABLE_ORCHARD_UI=ON
cmake --build build-qt --target test_i18n test_desktop_shell test_mining_output_zoom
QT_QPA_PLATFORM=offscreen ctest --test-dir build-qt --output-on-failure \
  -R '^(QtI18nChain|QtSeedPhraseNeverTranslated|QtUniversalTermsUntranslated|DesktopShell|MiningOutputZoom)$'
```

The translation test runs `lupdate` into a temporary directory, then checks
the extracted context and source pairs against the embedded catalogs. The
desktop test opens and cancels a synthetic payment review in all three
right-to-left languages. These checks do not judge the fluency of a translation.

For human review, use an isolated test wallet and sample addresses. Check that
labels match the steps in the instructions. Review setup, recovery, backups,
public and Orchard payments, viewing-key warnings, mining and reconnect
messages. Check long labels, font coverage and keyboard navigation at normal
and enlarged display scales on the intended operating systems. Confirm that
the words for a block candidate, a submitted payment and a confirmed payment
remain distinct.
