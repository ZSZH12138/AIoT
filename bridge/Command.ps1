param([ValidateSet('status','shutdown','speaker.volume','screen.test_cover','music.play','music.pause','music.resume','music.next','music.previous','music.get_volume','music.set_volume','music.adjust_volume','self.screen.get_state','self.screen.set_emotion','self.screen.show_text')][string]$Method='status',[string]$Query='',[string]$Artist='',[string]$Text='',[string]$Emotion='',[ValidateRange(0,100)][int]$Volume=50,[ValidateRange(-100,100)][int]$Delta=0)
$ErrorActionPreference='Stop'
$request=@{method=$Method;arguments=@{}}
if($Query){$request.arguments.query=$Query}
if($Artist){$request.arguments.artist=$Artist}
if($Text){$request.arguments.text=$Text}
if($Emotion){$request.arguments.emotion=$Emotion}
if($Method -eq 'speaker.volume' -or $Method -eq 'music.set_volume'){$request.arguments.volume=$Volume}
if($Method -eq 'music.adjust_volume'){$request.arguments.delta=$Delta}
$pipe=[IO.Pipes.NamedPipeClientStream]::new('.','XiaozhiMusicBridge',[IO.Pipes.PipeDirection]::InOut)
try {
    $pipe.Connect(3000)
    $writer=[IO.StreamWriter]::new($pipe,[Text.UTF8Encoding]::new($false),4096,$true)
    $writer.AutoFlush=$true
    $reader=[IO.StreamReader]::new($pipe,[Text.UTF8Encoding]::new($false),$false,4096,$true)
    $writer.WriteLine(($request | ConvertTo-Json -Depth 8 -Compress))
    $reader.ReadLine()
}finally{if($writer){$writer.Dispose()};if($reader){$reader.Dispose()};$pipe.Dispose()}
