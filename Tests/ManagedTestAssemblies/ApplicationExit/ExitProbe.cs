using System;
using System.Threading;
using GameEngine.Scripting;

public class ExitProbe : GameSystem
{
    private int m_Updates;
    private bool m_HasLoadedScene;

    public override void OnUpdate(float deltaTime)
    {
        ++m_Updates;
        Console.WriteLine("EXIT_PROBE_UPDATE " + m_Updates);
        // A run that loads another scene gets ten seconds of paced frames, so that the load can end.
        string sceneToLoad = Environment.GetEnvironmentVariable("EXIT_PROBE_SCENE");
        bool loadsScene = !string.IsNullOrEmpty(sceneToLoad);
        bool waitsForReveal = Environment.GetEnvironmentVariable("EXIT_PROBE_SCENE_TIME") == "AfterReveal";
        if (loadsScene && !m_HasLoadedScene && !(waitsForReveal && SceneLoader.IsLoading()))
        {
            m_HasLoadedScene = true;
            SceneLoader.Load(sceneToLoad);
        }
        if (m_Updates != (loadsScene ? 600 : 3))
            return;

        switch (Environment.GetEnvironmentVariable("EXIT_PROBE_MODE"))
        {
            case "Default":
                Application.RequestExit();
                break;
            case "Posted":
                var postingWorker = new Thread(() => MainThread.Post(() => Application.RequestExit(23)));
                postingWorker.Start();
                postingWorker.Join();
                break;
            case "Refused":
                var refusedWorker = new Thread(RequestExitFromWorker);
                refusedWorker.Start();
                refusedWorker.Join();
                Application.RequestExit(23);
                break;
            default:
                Application.RequestExit(23);
                break;
        }

        Console.WriteLine("EXIT_PROBE_AFTER_REQUEST");
    }

    public override void OnDestroy()
    {
        Console.WriteLine("EXIT_PROBE_DESTROY " + m_Updates);
    }

    private static void RequestExitFromWorker()
    {
        try
        {
            Application.RequestExit(91);
            Console.WriteLine("EXIT_PROBE_UNEXPECTED_ACCEPT");
        }
        catch (EngineCallException exception)
        {
            Console.WriteLine("EXIT_PROBE_REFUSED " + exception.Message);
        }
    }
}
