# Notices

## sane-hp200 backend

The backend implementation (`backend/hp200.c`, `backend/hp200_data.h`,
`backend/hp200_gen_data.py`, documentation and scripts) is licensed under
the GNU General Public License, version 2 or (at your option) any later
version.  See `LICENSE`.

## Captured protocol data

The files in `backend/hp200_data/` (`boot.json` and `hp_*.txt`/`hp_*.bin`)
and their generated representation in `backend/hp200_data.h` originate from
the MIT-licensed protocol captures of
[kropochev/scanjet200](https://github.com/kropochev/scanjet200):

```text
MIT License

Copyright (c) 2026 Kropochev Aleksandr

Permission is hereby granted, free of charge, to any person obtaining a copy
of this software and associated documentation files (the "Software"), to deal
in the Software without restriction, including without limitation the rights
to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
copies of the Software, and to permit persons to whom the Software is
furnished to do so, subject to the following conditions:

The above copyright notice and this permission notice shall be included in all
copies or substantial portions of the Software.

THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
SOFTWARE.
```

The same notice is included in `backend/hp200_data/LICENSE`.

## Autoconf Archive macros

The files in `compat-m4/` were obtained from the
[GNU Autoconf Archive](https://www.gnu.org/software/autoconf-archive/) and
retain their original permissive license notices in their headers.

## Trademarks

HP and ScanJet are trademarks of HP Inc.  This project is independent and is
not affiliated with or endorsed by HP.
