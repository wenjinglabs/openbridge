#requires -Version 7.0
# Independent build trees keep diagnostic flags out of build-art and releases.
param([string]$Sdk = "$env:LOCALAPPDATA\Android\Sdk",
      [string]$PreviousSource,
      [string]$CandidateSource,
      [ValidateSet('candidate','no-leaves','no-plan','diagnostic','previous')]
      [string[]]$Targets = @('candidate','no-leaves','no-plan','diagnostic'))
& "$PSScriptRoot/build-plugins.ps1" -Phase 1 -Sdk $Sdk -PreviousSource $PreviousSource -CandidateSource $CandidateSource -Targets $Targets
