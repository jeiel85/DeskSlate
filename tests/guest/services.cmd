@echo off
rem Windows' own service manager, lsass and RpcSs, started on demand.
sc query rpcss | find "SERVICE_NAME"
sc query rpcss | find /c "STOPPED"
sc qc rpcss | find "BINARY_PATH_NAME"
sc query nosuchservice >nul
echo missing: %errorlevel%
rem As Windows' updates do, the last two lines have a service start a while after Windows, which holds up those after it. The
rem next start takes that back: from its second run on, the test sees whether it did. A Windows without updates has no
rem DelayedAutostart here, and without it this would be what a person chose, which stays.
set service=HKLM\SYSTEM\CurrentControlSet\Services\DoSvc
reg query %service% /v Start | find /c "0x3"
reg add %service% /v Start /t REG_DWORD /d 2 /f >nul
reg add %service% /v DelayedAutostart /t REG_DWORD /d 1 /f >nul
