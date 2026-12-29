@echo off
set D=%TEMP%\pnt_links
if exist "%D%" rmdir /s /q "%D%"
mkdir "%D%\real\sub"
cd /d "%D%"
echo one> real\sub\a.txt
rem A target gets the names as the files have them, and need not be there.
mklink file real\SUB\a.txt > nul
mklink /d dir real\sub > nul
mklink /j junction Real > nul
mklink nowhere nothing\here > nul
dir /al | find "<"  | find /c ">"
dir /al | find "[real\sub\a.txt]" > nul && echo a file, relative
dir /al | find "SYMLINKD" | find "[real\sub]" > nul && echo a directory, relative
dir /al | find "JUNCTION" | find "\pnt_links\real]" > nul && echo a junction, from the root
type file
type JUNCTION\sub\A.TXT
type nowhere 2> nul || echo nowhere leads nowhere
echo two>> file
echo three> dir\b.txt
type real\sub\a.txt
dir /b real\sub
rem What goes is the link, not what is behind it.
ren junction other
del file nowhere
rmdir dir
mkdir tree
mklink /j tree\j real > nul
rmdir /s /q tree
rmdir other
dir /b
type real\sub\b.txt
rem A link in a circle ends.
mklink a b > nul
mklink b a > nul
type a 2> nul || echo no way through a circle
cd /d %TEMP%
rmdir /s /q "%D%"
if exist "%D%" (echo dir remains) else (echo cleaned up)
