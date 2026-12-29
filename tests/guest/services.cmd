@echo off
rem Windows' own service manager, lsass and RpcSs, started on demand.
sc query rpcss | find "SERVICE_NAME"
sc query rpcss | find /c "STOPPED"
sc qc rpcss | find "BINARY_PATH_NAME"
sc query nosuchservice >nul
echo missing: %errorlevel%
rem As Windows' updates do, the last line has a service start a while after Windows, which holds up those after it. The
rem next start takes that back: from its second run on, the test sees whether it did.
set service=HKLM\SYSTEM\CurrentControlSet\Services\DoSvc
reg query %service% /v Start | find /c "0x3"
reg add %service% /v Start /t REG_DWORD /d 2 /f >nul
