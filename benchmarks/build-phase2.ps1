#requires -Version 7.0
# Independent build trees keep diagnostic flags out of build-art and releases.
param([string]$Sdk = "$env:LOCALAPPDATA\Android\Sdk",
      [string]$PreviousSource,
      [string]$CandidateSource,
      [ValidateSet('candidate','no-text','no-buffers','no-char-leases','no-loans','no-lazy-fp','fallback','previous')]
      [string[]]$Targets = @('candidate','no-text','no-buffers','no-char-leases','no-loans','no-lazy-fp','fallback'))
& "$PSScriptRoot/build-plugins.ps1" -Phase 2 -Sdk $Sdk -PreviousSource $PreviousSource -CandidateSource $CandidateSource -Targets $Targets
