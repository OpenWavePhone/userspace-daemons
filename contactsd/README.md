# OpenWave contacts service

`contactsd` keeps the phone's contacts. Applications get them from `org.openwave.Contacts` on the system bus, usually
through the SDK's [`libopenwave-contacts`](https://github.com/OpenWavePhone/sdk/tree/main/libopenwave-contacts).

The contacts are in the database of
[qtcontacts-sqlite](https://github.com/OpenWavePhone/qtcontacts-sqlite-ow), which the service uses through Qt's contacts
module. Nobody else opens the database. It is in `/Data/System/Services/com.openwave.contactsd`, together with the photos.

## Permissions

The service adds the permissions `contacts.read` and `contacts.write` with the two `.json` files, which are installed in
`/etc/openwave/permissions.d`. permissiond asks the user, and `contactsd` asks permissiond again for every request. Only the
Contacts application doesn't need a permission. The service asks appd which application is calling.

The phone's shell shows who is calling. For that it may use `Match` and `GetPhoto`, and nothing else.

## The interface

Its methods are described in `org.openwave.Contacts1.xml`. Some rules:

- `Save` only changes the fields that it gets. Everything else about a contact stays, also what the interface doesn't know.
- The order of numbers and addresses is kept.
- What is deleted or replaced is erased from the files right away. qtcontacts-sqlite only marks it at first, for address
  books on the network, and the service has it cleaned up in the phone's own book. After a crash that happens at the next
  start.
- The signal `Changed` has no content, because every application can hear it.
- Photos and vCards are passed as descriptors. Only regular files are accepted. What the service hands out is a copy in
  sealed memory, and its own files never leave it. A photo is a JPEG or PNG of up to 4 MB, and the service doesn't look into
  it.
- A contact's `photo` is a name that changes with every new photo.
- `Match` knows that `0532 111 22 33` and `+90 532 111 22 33` are the same number: one of them may lack the country or the
  area, as long as seven digits are left. Shorter numbers, such as `112`, have to be equal.
- Names, numbers and what applications ask for don't appear in the log.

Contacts are sorted by the applications. OpenWave's Qt doesn't have ICU, and the service doesn't know the user's language.

## Files

| File | What it does |
| --- | --- |
| `main.cpp` | The bus interface and who may use it |
| `store.cpp` | The database, the photos and vCards |
| `card.cpp` | Turns a contact of Qt's module into the fields of the interface, and back |
| `number.cpp` | Compares phone numbers |

`tests/test-contactsd.sh` runs the service on a bus of its own with a database in a folder of the tests.
