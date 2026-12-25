# emu.ps1 <game> <seconds> [NAME=value ...]: puts the current build into Vita3K, runs it that long and keeps its log and pictures in out\<game>\t.
# GCN_INPUT=<script> presses buttons (gcn-recomp\runtime\input_script.h), GCN_SHOTS=<n> keeps every n-th picture ($env:VITA3K_CONFIG must then
# name a copy of config.yml with disable-surface-sync: false). Stops only the emulator it started itself.
param([string]$Game, [int]$Seconds, [Parameter(ValueFromRemainingArguments)][string[]]$Env)
Set-Location (Split-Path $PSScriptRoot)
$g = python -c "import json; from games import GAMES; print(json.dumps(GAMES['$Game']))" | ConvertFrom-Json
$id=$g.title_id; $b="out\$Game\build\vita"; $t="out\$Game\t"
$u="$env:APPDATA\Vita3K\Vita3K\ux0"; $a="$u\app\$id"; $d="$u\data\$($g.folder)"
New-Item -ItemType Directory -Force "$a\sce_sys","$d\iso","$d\shots",$t | Out-Null
Copy-Item $b\eboot.bin $a; Copy-Item $b\param.sfo,"out\$Game\sce_sys\icon0.png" "$a\sce_sys"
$other=if($g.other){$g.other}else{$g.text}
if($other){ Copy-Item "out\$other\build\vita\eboot.bin" "$a\other.self" }
foreach($f in $g.assets){ Copy-Item "out\$Game\$f" $a }
Set-Content "$d\env.txt" ($Env -join "`n")
Remove-Item "$d\shots\*.ppm","$t\*.ppm" -ErrorAction Ignore
$e=if($env:VITA3K){$env:VITA3K}else{'C:\Recomp Library\vita3k\app'}
$opt='--frontend','sdl','-r',$id; if($env:VITA3K_CONFIG){ $opt+='-c',('"'+$env:VITA3K_CONFIG+'"'),'-w','-f' }
$p=Start-Process "$e\Vita3K.exe" $opt -WorkingDirectory $e -RedirectStandardOutput "$PWD\$t\emu.log" -RedirectStandardError "$PWD\$t\emu.err" -PassThru
$end=(Get-Date).AddSeconds($Seconds)
while((Get-Date) -lt $end -and -not $p.HasExited){ Start-Sleep 1; if((Test-Path "$d\fatal.txt") -and (Get-Item "$d\fatal.txt").LastWriteTime -gt $p.StartTime){ Start-Sleep 1; break } }
if($p.HasExited){"emulator exited by itself, code $($p.ExitCode)"} else {Stop-Process -Id $p.Id -Force}
Remove-Item "$d\env.txt" -ErrorAction Ignore   # else the next start by hand presses buttons too
Start-Sleep 1; Copy-Item "$d\log.txt" "$t\vlog.txt"; Copy-Item "$d\shots\*.ppm" $t -ErrorAction Ignore
"$((Get-ChildItem $t\*.ppm).Count) pictures"
