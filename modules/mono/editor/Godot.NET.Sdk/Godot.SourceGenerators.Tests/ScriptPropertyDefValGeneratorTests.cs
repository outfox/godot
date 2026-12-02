using System.IO;
using System.Threading.Tasks;
using Xunit;

namespace Godot.SourceGenerators.Tests;

public class ScriptPropertyDefValGeneratorTests
{
    [Fact]
    public async Task ExportedFields()
    {
        await CSharpSourceGeneratorVerifier<ScriptPropertyDefValGenerator>.VerifyNoCompilerDiagnostics(
            new string[] { "ExportedFields.cs", "MoreExportedFields.cs" },
            new string[] { "ExportedFields_ScriptPropertyDefVal.generated.cs" }
        );
    }

    [Fact]
    public async Task ExportedProperties()
    {
        await CSharpSourceGeneratorVerifier<ScriptPropertyDefValGenerator>.VerifyNoCompilerDiagnostics(
            "ExportedProperties.cs",
            "ExportedProperties_ScriptPropertyDefVal.generated.cs"
        );
    }

    [Fact]
    public async Task ExportedProperties2()
    {
        await CSharpSourceGeneratorVerifier<ScriptPropertyDefValGenerator>.VerifyNoCompilerDiagnostics(
            "ExportedProperties2.cs", "ExportedProperties2_ScriptPropertyDefVal.generated.cs");
    }

    [Fact]
    public async Task ExportedComplexStrings()
    {
        await CSharpSourceGeneratorVerifier<ScriptPropertyDefValGenerator>.VerifyNoCompilerDiagnostics(
            "ExportedComplexStrings.cs",
            "ExportedComplexStrings_ScriptPropertyDefVal.generated.cs"
        );
    }

    [Fact]
    public async Task Inheritance()
    {
        var test = CSharpSourceGeneratorVerifier<ScriptPropertyDefValGenerator>.MakeVerifier(
            new[] { "Inheritance.cs" },
            new[] { "InheritanceBase_ScriptPropertyDefVal.generated.cs", "InheritanceChild_ScriptPropertyDefVal.generated.cs" }
        );
        // PropertyName is supplied by the companion ScriptPropertiesGenerator.
        foreach (string type in new[] { "InheritanceBase", "InheritanceChild" })
        {
            string file = $"{type}_ScriptProperties.generated.cs";
            test.TestState.Sources.Add((file, File.ReadAllText(Path.Combine(Constants.GeneratedSourceFolderPath, file))));
        }
        await test.RunAsync();
    }
}
